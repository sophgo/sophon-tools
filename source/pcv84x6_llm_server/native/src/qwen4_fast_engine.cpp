// Zero-copy pipelined 4-core static Qwen4-35B-A3B engine:
// - Tier 1: CPU PLE W4 lookup (uint64 N-gram hash + ARM64 NEON unpack, host/ion/auto placement)
// - Tier 2: CPU 1D/3D M-RoPE + CPU W8 grouped token embedding (11-launch single-burst decode)
// - Tier 3: CV84X6 ION mmap zero-copy I/O (WC+dsb inputs, Cached+invalidate outputs, Cached+flush 128K QSA KV)
// - 100% backwards compatible with legacy 61-net (quad4) and 73-net (head16) all-TPU BModels.
#include <bmruntime_interface.h>
#include <bmlib_runtime.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

#include "qwen4_cpu_ops.hpp"

namespace {

using cv84x6::q4cpu::bf16_to_f32;
using cv84x6::q4cpu::cpu_dsb_sy;
using cv84x6::q4cpu::embed_unpack_row_bf16;
using cv84x6::q4cpu::EmbedW8Header;
using cv84x6::q4cpu::f32_to_bf16;
using cv84x6::q4cpu::kPleMaxHeads;
using cv84x6::q4cpu::MRopeCpu;
using cv84x6::q4cpu::ple_lookup_token_bf16;
using cv84x6::q4cpu::PleW4Header;
using cv84x6::q4cpu::validate_embed_header;
using cv84x6::q4cpu::validate_ple_header;
using cv84x6::q4cpu::vision_normalize_cpu;
using cv84x6::q4cpu::vision_positions_cpu;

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
constexpr size_t kPageSize = 4096u;

inline constexpr size_t align_4k(size_t n) {
  return (n == 0) ? kPageSize : ((n + kPageSize - 1u) & ~(kPageSize - 1u));
}

inline double now_us() {
  using clk = std::chrono::steady_clock;
  return std::chrono::duration<double, std::micro>(clk::now().time_since_epoch()).count();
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

inline std::string dir_of_path(const char* path) {
  std::string s(path ? path : "");
  size_t pos = s.find_last_of('/');
  return (pos == std::string::npos) ? std::string(".") : s.substr(0, pos);
}

inline uint64_t read_host_mem_available_bytes() {
  FILE* f = std::fopen("/proc/meminfo", "r");
  if (!f) return 0;
  char line[256];
  uint64_t avail_kb = 0;
  while (std::fgets(line, sizeof(line), f)) {
    unsigned long long val = 0;
    if (std::sscanf(line, "MemAvailable: %llu kB", &val) == 1) {
      avail_kb = static_cast<uint64_t>(val);
      break;
    }
  }
  std::fclose(f);
  return avail_kb * 1024ull;
}

inline bool pread_all(int fd, void* dst, size_t bytes, uint64_t offset) {
  uint8_t* p = static_cast<uint8_t*>(dst);
  size_t done = 0;
  constexpr size_t kChunk = 16u * 1024u * 1024u;
  while (done < bytes) {
    size_t want = std::min(kChunk, bytes - done);
    ssize_t n = ::pread(fd, p + done, want, static_cast<off_t>(offset + done));
    if (n <= 0) return false;
    done += static_cast<size_t>(n);
  }
  return true;
}

inline void tile4_row_bf16(uint16_t* dst_8192, const uint16_t* src_2048) {
  std::memcpy(dst_8192 + 0 * kHidden, src_2048, kHidden * 2);
  std::memcpy(dst_8192 + 1 * kHidden, src_2048, kHidden * 2);
  std::memcpy(dst_8192 + 2 * kHidden, src_2048, kHidden * 2);
  std::memcpy(dst_8192 + 3 * kHidden, src_2048, kHidden * 2);
}

struct MappedDevMem {
  bm_device_mem_t mem{};
  void* vaddr = nullptr;
  size_t map_size = 0;
  bool cached = true;
};

enum class PleMemMode { Host, Ion };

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
  bool profile = false;

  // Feature flags auto-detected from loaded BModel (supports 51-net CPU-PLE, 61-net quad4, 73-net head16)
  bool use_cpu_ple = false;
  bool use_cpu_embed = false;
  bool use_cpu_rope = false;
  bool use_cpu_vis_norm = false;
  bool use_cpu_vis_pos = false;
  bool use_ple_quad = false;
  bool use_lm_argmax = false;
  bool embed_is_bf16_tiled = false;
  bool decode_prep_is_rope = false;
  bool ple_ids_two_stage = false;
  PleMemMode ple_mem_mode = PleMemMode::Host;

  // CPU Tier 1 & Tier 2 tables
  PleW4Header ple_hdr{};
  const uint8_t* ple_head_ptrs[kPleMaxHeads]{};
  void* ple_host_mmap = nullptr;
  size_t ple_host_mmap_size = 0;
  bm_device_mem_t ple_ion_mem[kPleMaxHeads]{};
  uint64_t ple_bytes_loaded = 0;

  EmbedW8Header embed_hdr{};
  const uint8_t* embed_base_ptr = nullptr;
  void* embed_host_mmap = nullptr;
  size_t embed_host_mmap_size = 0;
  bm_device_mem_t embed_ion_mem{};
  uint64_t embed_bytes_loaded = 0;

  MRopeCpu mrope{};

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

  // All allocated device buffers for clean teardown (mapped buffers are ALWAYS unmapped before free!)
  std::vector<MappedDevMem> owned_mapped;
  std::vector<bm_device_mem_t> owned_mems;

  // Core trunk device buffers + ION mmap virtual addresses
  bm_device_mem_t res_buf[2]{};
  void* res0_vaddr = nullptr;  // WC mmap (CPU-write-only input to stage_0)
  bm_device_mem_t conv_buf[2][kNumLinear]{};
  bm_device_mem_t rec_buf[kNumLinear]{};
  bm_device_mem_t rec_backup[kLinearPerStage]{};  // for 2-pass exact QSA at pos >= 2051
  bm_device_mem_t ple_hist_buf[2]{};
  bm_device_mem_t hk_buf[kNumStages]{};
  bm_device_mem_t hv_buf[kNumStages]{};
  void* hk_vaddr[kNumStages]{};  // Cached mmap (bidirectional: TPU write, CPU read/gather+flush)
  void* hv_vaddr[kNumStages]{};  // Cached mmap
  bm_device_mem_t k_tmp_buf{};
  bm_device_mem_t v_tmp_buf{};
  void* k_tmp_vaddr = nullptr;  // Cached mmap
  void* v_tmp_vaddr = nullptr;  // Cached mmap
  bm_device_mem_t mixed_one_buf[kNumStages]{};
  void* mixed_one_vaddr[kNumStages]{};  // Cached mmap
  bm_device_mem_t dev_mixed_hist[kNumStages]{};  // max_stage_win * 4KB (lazy Cached mmap read for QSA/snapshot)
  void* dev_mixed_hist_vaddr[kNumStages]{};      // Cached mmap
  bm_device_mem_t dev_cos_hist{};                // legacy TPU decode_prep only
  bm_device_mem_t dev_sin_hist{};                // legacy TPU decode_prep only
  bm_device_mem_t lm_out_buf[kLmChunks]{};
  bm_device_mem_t lm_am_val_dev{};
  bm_device_mem_t lm_am_idx_dev{};
  void* lm_am_val_vaddr = nullptr;  // Cached mmap
  void* lm_am_idx_vaddr = nullptr;  // Cached mmap

  // Prefill batch buffers (WC mmap for CPU-write-only inputs)
  bm_device_mem_t pf_res_buf{};
  bm_device_mem_t pf_ple_buf{};
  bm_device_mem_t pf_cos_buf{};
  bm_device_mem_t pf_sin_buf{};
  bm_device_mem_t pf_mask_buf{};
  void* pf_res_vaddr = nullptr;
  void* pf_ple_vaddr = nullptr;
  void* pf_cos_vaddr = nullptr;
  void* pf_sin_vaddr = nullptr;
  void* pf_mask_vaddr = nullptr;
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
  void* dec_ple_vaddr = nullptr;   // WC mmap
  void* dec_cos_vaddr = nullptr;   // WC mmap
  void* dec_sin_vaddr = nullptr;   // WC mmap
  void* dec_mask_vaddr = nullptr;  // WC mmap

  // QSA aux buffers (WC mmap inputs, Cached mmap outputs)
  bm_device_mem_t qsa_hidden_dev{};
  bm_device_mem_t qsa_cos_dev{};
  bm_device_mem_t qsa_sin_dev{};
  bm_device_mem_t qsa_queries_dev{};
  bm_device_mem_t qsa_comp_out_dev{};
  bm_device_mem_t qsa_sel_q_dev{};
  bm_device_mem_t qsa_sel_k_dev{};
  bm_device_mem_t qsa_sel_cnt_dev{};
  bm_device_mem_t qsa_sel_idx_dev{};
  void* qsa_hidden_vaddr = nullptr;    // WC mmap
  void* qsa_cos_vaddr = nullptr;       // WC mmap
  void* qsa_sin_vaddr = nullptr;       // WC mmap
  void* qsa_queries_vaddr = nullptr;   // Cached mmap
  void* qsa_comp_out_vaddr = nullptr;  // Cached mmap
  void* qsa_sel_q_vaddr = nullptr;     // WC mmap
  void* qsa_sel_k_vaddr = nullptr;     // WC mmap
  void* qsa_sel_cnt_vaddr = nullptr;   // WC mmap
  void* qsa_sel_idx_vaddr = nullptr;   // Cached mmap

  // Session state
  int length = 0;
  int position = 0;
  int conv_bank = 0;
  int ple_bank = 0;
  int ple_prev[2]{0, 0};  // [older, prev]

  // Host-side history for lazy TPU QSA & 128K Host-RAM KV archive (allocated on demand at pos >= 2051)
  int host_kv_len = 0;
  int hist_base = 0;
  int host_hist_synced = 0;
  std::vector<uint16_t> host_hk[kNumStages];     // host_kv_len * 512 bf16
  std::vector<uint16_t> host_hv[kNumStages];     // host_kv_len * 512 bf16
  std::vector<uint16_t> mixed_hist[kNumStages];  // (host_hist_synced - hist_base) * 2048 bf16
  std::vector<float> cos_hist;                   // (use_cpu_rope ? length : host_hist_synced) - hist_base rows * 64
  std::vector<float> sin_hist;                   // same
  std::vector<float> qsa_compressed[kNumStages]; // qsa_groups_done * 128 f32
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

  bool alloc_mapped(bm_device_mem_t* out, void** vaddr_out, size_t req_bytes, bool cached) {
    const size_t sz = align_4k(req_bytes);
    if (sz == 0 || sz > 0x7FFFF000ull) return false;  // strictly < 2 GiB (safe for 32-bit bmlib/ioctl)
    if (bm_malloc_device_byte(dev, out, static_cast<unsigned int>(sz)) != BM_SUCCESS) {
      return false;
    }
    if ((out->u.device.device_addr & (kPageSize - 1u)) != 0) {
      std::fprintf(stderr, "[q4f] ION alloc addr 0x%llx not 4KB aligned\n",
                   static_cast<unsigned long long>(out->u.device.device_addr));
      bm_free_device(dev, *out);
      *out = bm_device_mem_t{};
      return false;
    }
    unsigned long long va = 0;
    bm_status_t st = cached ? bm_mem_mmap_device_mem(dev, out, &va)
                            : bm_mem_mmap_device_mem_no_cache(dev, out, &va);
    if (st != BM_SUCCESS || va == 0) {
      std::fprintf(stderr, "[q4f] ION mmap (%s) failed for %zu bytes (rc=%d)\n",
                   cached ? "cached" : "wc", sz, int(st));
      bm_free_device(dev, *out);
      *out = bm_device_mem_t{};
      return false;
    }
    void* ptr = reinterpret_cast<void*>(va);
    owned_mapped.push_back(MappedDevMem{*out, ptr, sz, cached});
    if (vaddr_out) *vaddr_out = ptr;
    return true;
  }

  bool read_cached(bm_device_mem_t& mem, const void* vaddr, void* dst, size_t bytes, size_t offset = 0) {
    if (bytes == 0) return true;
    if (bm_mem_invalidate_partial_device_mem(dev, &mem, static_cast<unsigned int>(offset),
                                             static_cast<unsigned int>(bytes)) != BM_SUCCESS) {
      return false;
    }
    std::memcpy(dst, static_cast<const uint8_t*>(vaddr) + offset, bytes);
    return true;
  }

  bool flush_cached(bm_device_mem_t& mem, size_t bytes, size_t offset = 0) {
    if (bytes == 0) return true;
    return bm_mem_flush_partial_device_mem(dev, &mem, static_cast<unsigned int>(offset),
                                           static_cast<unsigned int>(bytes)) == BM_SUCCESS;
  }

  bool load_ple_w4(const std::string& path, PleMemMode mode) {
    int fd = ::open(path.c_str(), O_RDONLY);
    if (fd < 0) {
      std::fprintf(stderr, "[q4f] missing external PLE table: %s\n", path.c_str());
      return false;
    }
    struct stat st{};
    if (::fstat(fd, &st) != 0 || st.st_size < static_cast<off_t>(sizeof(PleW4Header))) {
      ::close(fd);
      return false;
    }
    const uint64_t fbytes = static_cast<uint64_t>(st.st_size);
    if (!pread_all(fd, &ple_hdr, sizeof(ple_hdr), 0) || !validate_ple_header(ple_hdr, fbytes)) {
      std::fprintf(stderr, "[q4f] invalid ple_w4.bin header or size (%llu B): %s\n",
                   static_cast<unsigned long long>(fbytes), path.c_str());
      ::close(fd);
      return false;
    }
    if (mode == PleMemMode::Host) {
      void* p = ::mmap(nullptr, static_cast<size_t>(fbytes), PROT_READ, MAP_PRIVATE | MAP_POPULATE, fd, 0);
      if (p == MAP_FAILED) {
        p = ::mmap(nullptr, static_cast<size_t>(fbytes), PROT_READ, MAP_PRIVATE, fd, 0);
        if (p == MAP_FAILED) {
          std::fprintf(stderr, "[q4f] mmap failed for %s (%llu B)\n", path.c_str(),
                       static_cast<unsigned long long>(fbytes));
          ::close(fd);
          return false;
        }
        ::madvise(p, static_cast<size_t>(fbytes), MADV_WILLNEED);
      }
      ::close(fd);
      ple_host_mmap = p;
      ple_host_mmap_size = static_cast<size_t>(fbytes);
      const uint8_t* data_base = static_cast<const uint8_t*>(p) + ple_hdr.data_offset;
      for (uint32_t h = 0; h < ple_hdr.num_heads; ++h) {
        ple_head_ptrs[h] = data_base + ple_hdr.head_offsets[h] * ple_hdr.row_stride;
      }
    } else {
      // ION Cached mmap per head (each head ~629 MiB < 4 GiB, avoiding 32-bit bmlib size/flush limits)
      for (uint32_t h = 0; h < ple_hdr.num_heads; ++h) {
        const size_t head_bytes = static_cast<size_t>(ple_hdr.head_vocab_sizes[h]) * ple_hdr.row_stride;
        void* vaddr = nullptr;
        if (!alloc_mapped(&ple_ion_mem[h], &vaddr, head_bytes, /*cached=*/true)) {
          ::close(fd);
          return false;
        }
        const uint64_t file_off = ple_hdr.data_offset + ple_hdr.head_offsets[h] * ple_hdr.row_stride;
        if (!pread_all(fd, vaddr, head_bytes, file_off)) {
          std::fprintf(stderr, "[q4f] pread failed for PLE head %u\n", h);
          ::close(fd);
          return false;
        }
        ple_head_ptrs[h] = static_cast<const uint8_t*>(vaddr);
      }
      ::close(fd);
    }
    ple_bytes_loaded = fbytes;
    return true;
  }

  bool load_embed_w8(const std::string& path, PleMemMode mode) {
    int fd = ::open(path.c_str(), O_RDONLY);
    if (fd < 0) {
      std::fprintf(stderr, "[q4f] missing external embedding table: %s\n", path.c_str());
      return false;
    }
    struct stat st{};
    if (::fstat(fd, &st) != 0 || st.st_size < static_cast<off_t>(sizeof(EmbedW8Header))) {
      ::close(fd);
      return false;
    }
    const uint64_t fbytes = static_cast<uint64_t>(st.st_size);
    if (!pread_all(fd, &embed_hdr, sizeof(embed_hdr), 0) ||
        !validate_embed_header(embed_hdr, fbytes, kVocab, kHidden)) {
      std::fprintf(stderr, "[q4f] invalid embed_w8.bin header or size (%llu B): %s\n",
                   static_cast<unsigned long long>(fbytes), path.c_str());
      ::close(fd);
      return false;
    }
    const size_t payload_bytes = static_cast<size_t>(fbytes - embed_hdr.data_offset);
    if (mode == PleMemMode::Host) {
      void* p = ::mmap(nullptr, static_cast<size_t>(fbytes), PROT_READ, MAP_PRIVATE | MAP_POPULATE, fd, 0);
      if (p == MAP_FAILED) {
        p = ::mmap(nullptr, static_cast<size_t>(fbytes), PROT_READ, MAP_PRIVATE, fd, 0);
        if (p == MAP_FAILED) {
          ::close(fd);
          return false;
        }
        ::madvise(p, static_cast<size_t>(fbytes), MADV_WILLNEED);
      }
      ::close(fd);
      embed_host_mmap = p;
      embed_host_mmap_size = static_cast<size_t>(fbytes);
      embed_base_ptr = static_cast<const uint8_t*>(p) + embed_hdr.data_offset;
    } else {
      void* vaddr = nullptr;
      if (!alloc_mapped(&embed_ion_mem, &vaddr, payload_bytes, /*cached=*/true)) {
        ::close(fd);
        return false;
      }
      if (!pread_all(fd, vaddr, payload_bytes, embed_hdr.data_offset)) {
        ::close(fd);
        return false;
      }
      ::close(fd);
      embed_base_ptr = static_cast<const uint8_t*>(vaddr);
    }
    embed_bytes_loaded = fbytes;
    return true;
  }

  ~FastEngine() {
    if (ple_host_mmap) {
      ::munmap(ple_host_mmap, ple_host_mmap_size);
      ple_host_mmap = nullptr;
    }
    if (embed_host_mmap) {
      ::munmap(embed_host_mmap, embed_host_mmap_size);
      embed_host_mmap = nullptr;
    }
    // Strictly unmap every ION mmap before freeing its device memory!
    for (auto it = owned_mapped.rbegin(); it != owned_mapped.rend(); ++it) {
      if (it->vaddr && dev) {
        bm_mem_unmap_device_mem(dev, it->vaddr, static_cast<int>(it->map_size));
      }
      if (dev) {
        bm_free_device(dev, it->mem);
      }
    }
    owned_mapped.clear();
    for (auto it = owned_mems.rbegin(); it != owned_mems.rend(); ++it) {
      if (dev) bm_free_device(dev, *it);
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
    // Zero device states (working KV is Cached mmap, QSA keys are WC mmap)
    const size_t kv_dev_bytes = size_t(max_stage_win) * kKvRowBytes;
    std::vector<uint8_t> z(kRecElems * 2, 0);
    for (int i = 0; i < kNumLinear; ++i) {
      if (bm_memcpy_s2d_partial(dev, conv_buf[0][i], z.data(), kConvDim * kConvK * 2) != BM_SUCCESS) return false;
      if (bm_memcpy_s2d_partial(dev, rec_buf[i], z.data(), kRecElems * 2) != BM_SUCCESS) return false;
    }
    if (bm_memcpy_s2d_partial(dev, ple_hist_buf[0], z.data(), kResDim * kPleHistCols * 2) != BM_SUCCESS) return false;
    for (int s = 0; s < kNumStages; ++s) {
      std::memset(hk_vaddr[s], 0, kv_dev_bytes);
      std::memset(hv_vaddr[s], 0, kv_dev_bytes);
      if (!flush_cached(hk_buf[s], kv_dev_bytes)) return false;
      if (!flush_cached(hv_buf[s], kv_dev_bytes)) return false;
    }
    std::memset(qsa_sel_k_vaddr, 0, size_t(qsa_max_groups) * 128 * 4);
    cpu_dsb_sy();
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
        if (!read_cached(hk_buf[s], hk_vaddr[s], host_hk[s].data(), bytes)) return false;
        if (!read_cached(hv_buf[s], hv_vaddr[s], host_hv[s].data(), bytes)) return false;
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
      if (!read_cached(dev_mixed_hist[s], dev_mixed_hist_vaddr[s], tmp_mx.data(),
                       size_t(n) * kHidden * 2, off_rows * kHidden * 2)) {
        return false;
      }
      mixed_hist[s].insert(mixed_hist[s].end(), tmp_mx.begin(), tmp_mx.end());
    }
    if (!use_cpu_rope) {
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
    }
    host_hist_synced = length;
    return true;
  }

  // Launch 4-core 1-token RoPE Gather table (legacy 61-net): pos[1] -> cos_bf16, sin_bf16, cos_f32, sin_f32.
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

  // Launch 4-core ple_quad_0..3 (legacy 61-net)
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

  // Launch text_positions on TPU (legacy 61/73-net)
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

  // Legacy 73-net head16 PLE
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
    return launch(net, ins, outs);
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
      if (!read_cached(lm_am_val_dev, lm_am_val_vaddr, vals, sizeof(vals))) return false;
      if (!read_cached(lm_am_idx_dev, lm_am_idx_vaddr, idxs, sizeof(idxs))) return false;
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

  // Run qsa_group_{s} on 4 consecutive tokens using zero-copy ION mmap
  bool run_qsa_group(int s, const float* hidden4, const float* cos4, const float* sin4,
                     float* queries_4x4x128, float* comp_key_128) {
    std::memcpy(qsa_hidden_vaddr, hidden4, 4 * kHidden * 4);
    std::memcpy(qsa_cos_vaddr, cos4, 4 * kRopeDim * 4);
    std::memcpy(qsa_sin_vaddr, sin4, 4 * kRopeDim * 4);
    cpu_dsb_sy();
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
      if (!read_cached(qsa_queries_dev, qsa_queries_vaddr, queries_4x4x128, 4 * 4 * 128 * 4)) return false;
    }
    if (comp_key_128) {
      if (!read_cached(qsa_comp_out_dev, qsa_comp_out_vaddr, comp_key_128, 128 * 4)) return false;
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
    std::memcpy(qsa_sel_q_vaddr, query_4x128, 4 * 128 * 4);
    if (complete > 0) {
      std::memcpy(qsa_sel_k_vaddr, qsa_compressed[s].data(), size_t(complete) * 128 * 4);
    }
    std::memcpy(qsa_sel_cnt_vaddr, &fcnt, 4);
    cpu_dsb_sy();
    const auto* net = qsa_select_net;
    const auto& st = net->stages[0];
    bm_tensor_t ins[3] = {
        make_t(qsa_sel_q_dev, net->input_dtypes[0], st.input_shapes[0]),
        make_t(qsa_sel_k_dev, net->input_dtypes[1], st.input_shapes[1]),
        make_t(qsa_sel_cnt_dev, net->input_dtypes[2], st.input_shapes[2]),
    };
    bm_tensor_t out0 = make_t(qsa_sel_idx_dev, net->output_dtypes[0], st.output_shapes[0]);
    if (!launch(net, ins, &out0) || bm_thread_sync(dev) != BM_SUCCESS) return false;
    return read_cached(qsa_sel_idx_dev, qsa_sel_idx_vaddr, out_indices, kQsaSelectOut * 4);
  }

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
  // - Tier 1+2+3 (51-net CPU-PLE): CPU PLE+Embed+RoPE -> WC mmap + dsb sy -> 1-Burst 11 launches -> Cached invalidate argmax!
  // - Legacy 61-net quad4: 2-Burst 18 launches
  // - Legacy 73-net head16: full fallback
  bool decode_one_fast(int32_t tok, int* out_next, float* out_logits) {
    const int pos = length;
    const int st_idx = pick_stage_idx(0, pos);
    const int win = stage_wins[0][st_idx];

    const uint16_t bf_zero = f32_to_bf16(0.0f);
    const uint16_t bf_neg = f32_to_bf16(-10000.0f);
    uint16_t h_mask_stack[kMaskStrideElems];
    for (int i = 0; i < pos; ++i) h_mask_stack[i] = bf_zero;
    for (int i = pos; i < win; ++i) h_mask_stack[i] = bf_neg;
    h_mask_stack[win] = bf_zero;

    if (use_cpu_ple && use_cpu_embed && use_cpu_rope) {
      if (position < 0 || position >= capacity) return false;
      if (tok < 0 || tok >= kVocab) return false;
      const double t0 = profile ? now_us() : 0.0;

      // 1) CPU PLE W4 + CPU W8 Embed + CPU 1D M-RoPE into L1-hot stack buffers
      const int32_t prev_t = ple_prev[1];
      const int32_t older_t = ple_prev[0];
      if (tok == eos_id) {
        ple_prev[0] = eos_id;
        ple_prev[1] = eos_id;
      } else {
        ple_prev[0] = ple_prev[1];
        ple_prev[1] = tok;
      }

      uint16_t h_ple[kHidden];
      ple_lookup_token_bf16(ple_hdr, ple_head_ptrs, tok, prev_t, older_t, h_ple);

      uint16_t h_emb[kHidden];
      embed_unpack_row_bf16(embed_base_ptr + static_cast<size_t>(tok) * embed_hdr.row_stride, kHidden, h_emb);

      float h_cos_f32[kRopeDim], h_sin_f32[kRopeDim];
      uint16_t h_cos_bf[kRopeDim], h_sin_bf[kRopeDim];
      position = mrope.step(position, -1, h_cos_f32, h_sin_f32, h_cos_bf, h_sin_bf);
      cos_hist.insert(cos_hist.end(), h_cos_f32, h_cos_f32 + kRopeDim);
      sin_hist.insert(sin_hist.end(), h_sin_f32, h_sin_f32 + kRopeDim);

      const double t1 = profile ? now_us() : 0.0;

      // 2) Zero-copy sequential WC mmap writes + single dsb sy (zero S2D ioctls!)
      tile4_row_bf16(static_cast<uint16_t*>(res0_vaddr), h_emb);
      std::memcpy(dec_ple_vaddr, h_ple, kHidden * 2);
      std::memcpy(dec_cos_vaddr, h_cos_bf, kRopeDim * 2);
      std::memcpy(dec_sin_vaddr, h_sin_bf, kRopeDim * 2);
      std::memcpy(dec_mask_vaddr, h_mask_stack, size_t(win + 1) * 2);
      cpu_dsb_sy();

      const double t2 = profile ? now_us() : 0.0;

      // 3) Single-Burst 11x 4-core TPU launches (stage_0..9 + lm_head <= 16-slot hwq) + ONE bm_thread_sync!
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
      }
      if (!launch_lm_head(res_buf[kNumStages & 1])) return false;
      if (bm_thread_sync(dev) != BM_SUCCESS) return false;

      const double t3 = profile ? now_us() : 0.0;

      conv_bank = cb_out;
      ple_bank = pb_out;
      length += 1;
      bool ok = read_logits_and_argmax(out_next, out_logits);
      if (profile) {
        const double t4 = now_us();
        std::fprintf(stderr, "[q4f-prof] dec pos=%d win=%d cpu_us=%.1f wc_us=%.1f tpu_us=%.1f d2s_us=%.1f tot_us=%.1f\n",
                     pos, win, t1 - t0, t2 - t1, t3 - t2, t4 - t3, t4 - t0);
      }
      return ok;
    }

    // Legacy 61-net quad4 single-token decode path (with Tier 3 zero-copy dec_mask + lm_am)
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
      std::memcpy(dec_mask_vaddr, h_mask_stack, size_t(win + 1) * 2);
      cpu_dsb_sy();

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
    std::memcpy(dec_mask_vaddr, h_mask_stack, size_t(win + 1) * 2);
    cpu_dsb_sy();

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
      uint16_t h_emb[kHidden], h_ple0[kHidden], h_c[kRopeDim], h_s[kRopeDim];
      if (bm_memcpy_d2s_partial(dev, f_emb, embed_out_dev, kHidden * 4) != BM_SUCCESS) return false;
      if (bm_memcpy_d2s_partial(dev, f_lex, ple_lex_out_dev, kHidden * 4) != BM_SUCCESS) return false;
      for (int k = 0; k < kHidden; ++k) {
        h_emb[k] = f32_to_bf16(f_emb[k]);
        h_ple0[k] = f32_to_bf16(f_lex[k]);
      }
      for (int k = 0; k < kRopeDim; ++k) {
        h_c[k] = f32_to_bf16(h_cos[k]);
        h_s[k] = f32_to_bf16(h_sin[k]);
      }
      tile4_row_bf16(static_cast<uint16_t*>(res0_vaddr), h_emb);
      std::memcpy(dec_ple_vaddr, h_ple0, kHidden * 2);
      std::memcpy(dec_cos_vaddr, h_c, kRopeDim * 2);
      std::memcpy(dec_sin_vaddr, h_s, kRopeDim * 2);
      cpu_dsb_sy();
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
      if (!read_cached(mixed_one_buf[s], mixed_one_vaddr[s], tmp_mx, kHidden * 2)) return false;
      mixed_hist[s].insert(mixed_hist[s].end(), tmp_mx, tmp_mx + kHidden);
    }
    host_hist_synced = length;
    return read_logits_and_argmax(out_next, out_logits);
  }

  // Pipelined multi-token prefill for tokens all at pos < 2051 (text or VLM!).
  bool prefill_chunk_causal(const int32_t* token_ids, int count,
                            const int32_t* patches, const float* image_embeds, int num_image_embeds, int* img_cursor,
                            bool compute_logits, int* out_next, float* out_logits) {
    const bool cpu_front = (use_cpu_ple && use_cpu_embed && use_cpu_rope);
    const bool fast_front = (!cpu_front && use_ple_quad && embed_is_bf16_tiled && ple_ids_two_stage);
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
      const bool dev_only_hist = cpu_front || (fast_front && decode_prep_is_rope && all_text);
      if (!dev_only_hist) {
        if (!ensure_host_hist_synced()) return false;
      }

      const double t0 = profile ? now_us() : 0.0;
      const uint16_t bf_zero = f32_to_bf16(0.0f);
      const uint16_t bf_neg = f32_to_bf16(-10000.0f);
      uint16_t* pf_mask_p = static_cast<uint16_t*>(pf_mask_vaddr);
      for (int i = 0; i < n; ++i) {
        const int cur_pos = length + i;
        const int st_idx = pick_stage_idx(0, cur_pos);
        const int win = stage_wins[0][st_idx];
        uint16_t h_mrow[kMaskStrideElems];
        for (int k = 0; k < cur_pos; ++k) h_mrow[k] = bf_zero;
        for (int k = cur_pos; k < win; ++k) h_mrow[k] = bf_neg;
        h_mrow[win] = bf_zero;
        std::memcpy(pf_mask_p + size_t(i) * kMaskStrideElems, h_mrow, size_t(win + 1) * 2);
      }

      if (cpu_front) {
        // 1) Precompute sequential PLE windows, image indices, and M-RoPE (1D & 3D)
        std::vector<int32_t> ple_wins(size_t(n) * 3);
        std::vector<int> img_row_idx(size_t(n), -1);
        uint16_t* pf_cos_p = static_cast<uint16_t*>(pf_cos_vaddr);
        uint16_t* pf_sin_p = static_cast<uint16_t*>(pf_sin_vaddr);
        for (int i = 0; i < n; ++i) {
          const int32_t t = token_ids[done + i];
          if (t < 0 || t >= kVocab) return false;
          ple_wins[size_t(i) * 3 + 0] = t;
          ple_wins[size_t(i) * 3 + 1] = ple_prev[1];
          ple_wins[size_t(i) * 3 + 2] = ple_prev[0];
          if (t == eos_id) {
            ple_prev[0] = eos_id;
            ple_prev[1] = eos_id;
          } else {
            ple_prev[0] = ple_prev[1];
            ple_prev[1] = t;
          }
          const int patch = patches ? patches[done + i] : -1;
          if (patch >= 0) {
            if (!image_embeds || *img_cursor >= num_image_embeds) return false;
            img_row_idx[i] = (*img_cursor)++;
          }
          if (position < 0 || position >= capacity) return false;
          float c_f32[kRopeDim], s_f32[kRopeDim];
          uint16_t c_bf[kRopeDim], s_bf[kRopeDim];
          position = mrope.step(position, patch, c_f32, s_f32, c_bf, s_bf);
          cos_hist.insert(cos_hist.end(), c_f32, c_f32 + kRopeDim);
          sin_hist.insert(sin_hist.end(), s_f32, s_f32 + kRopeDim);
          std::memcpy(pf_cos_p + size_t(i) * kRopeStrideElems, c_bf, kRopeDim * 2);
          std::memcpy(pf_sin_p + size_t(i) * kRopeStrideElems, s_bf, kRopeDim * 2);
        }

        // 2) Parallel CPU PLE W4 + Embed W8 unpack straight into WC mmap pf_ple_buf & pf_res_buf
        uint16_t* pf_res_p = static_cast<uint16_t*>(pf_res_vaddr);
        uint16_t* pf_ple_p = static_cast<uint16_t*>(pf_ple_vaddr);
        auto worker = [&](int lo, int hi) {
          uint16_t tmp_ple[kHidden];
          uint16_t tmp_emb[kHidden];
          for (int i = lo; i < hi; ++i) {
            ple_lookup_token_bf16(ple_hdr, ple_head_ptrs,
                                  ple_wins[size_t(i) * 3 + 0],
                                  ple_wins[size_t(i) * 3 + 1],
                                  ple_wins[size_t(i) * 3 + 2],
                                  tmp_ple);
            std::memcpy(pf_ple_p + size_t(i) * kHidden, tmp_ple, kHidden * 2);
            if (img_row_idx[i] >= 0) {
              const float* row_f = image_embeds + size_t(img_row_idx[i]) * kHidden;
              for (int k = 0; k < kHidden; ++k) tmp_emb[k] = f32_to_bf16(row_f[k]);
            } else {
              const int32_t t = token_ids[done + i];
              embed_unpack_row_bf16(embed_base_ptr + static_cast<size_t>(t) * embed_hdr.row_stride, kHidden, tmp_emb);
            }
            tile4_row_bf16(pf_res_p + size_t(i) * kResDim, tmp_emb);
          }
        };

        const int n_threads = (n >= 16) ? std::min(4, n / 4) : 1;
        if (n_threads <= 1) {
          worker(0, n);
        } else {
          std::vector<std::thread> pool;
          pool.reserve(size_t(n_threads - 1));
          const int step = (n + n_threads - 1) / n_threads;
          for (int ti = 1; ti < n_threads; ++ti) {
            int lo = ti * step;
            int hi = std::min(n, lo + step);
            if (lo < hi) pool.emplace_back(worker, lo, hi);
          }
          worker(0, std::min(n, step));
          for (auto& th : pool) th.join();
        }
        cpu_dsb_sy();
      } else if (fast_front) {
        cpu_dsb_sy();  // flush pf_mask_vaddr writes before TPU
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
        if (!all_text) {
          uint16_t h_emb[kHidden];
          uint16_t* pf_res_p = static_cast<uint16_t*>(pf_res_vaddr);
          for (int i = 0; i < n; ++i) {
            if (patches[done + i] >= 0) {
              if (!image_embeds || *img_cursor >= num_image_embeds) return false;
              const float* row_f = image_embeds + size_t((*img_cursor)++) * kHidden;
              for (int k = 0; k < kHidden; ++k) h_emb[k] = f32_to_bf16(row_f[k]);
              tile4_row_bf16(pf_res_p + size_t(i) * kResDim, h_emb);
            }
          }
          cpu_dsb_sy();
        }
      } else {
        cpu_dsb_sy();
        std::vector<float> f_emb(8 * kHidden);
        std::vector<float> f_lex(8 * kHidden);
        int32_t ids_16x8[16 * 8];
        uint16_t* pf_res_p = static_cast<uint16_t*>(pf_res_vaddr);
        uint16_t* pf_ple_p = static_cast<uint16_t*>(pf_ple_vaddr);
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

          uint16_t tmp_emb[kHidden], tmp_ple[kHidden];
          for (int j = 0; j < b; ++j) {
            int idx = off + j;
            const float* row_f = f_emb.data() + j * kHidden;
            if (patches && patches[done + idx] >= 0) {
              if (!image_embeds || *img_cursor >= num_image_embeds) return false;
              row_f = image_embeds + size_t((*img_cursor)++) * kHidden;
            }
            for (int k = 0; k < kHidden; ++k) tmp_emb[k] = f32_to_bf16(row_f[k]);
            tile4_row_bf16(pf_res_p + size_t(idx) * kResDim, tmp_emb);
            const float* lex_f = f_lex.data() + j * kHidden;
            for (int k = 0; k < kHidden; ++k) tmp_ple[k] = f32_to_bf16(lex_f[k]);
            std::memcpy(pf_ple_p + size_t(idx) * kHidden, tmp_ple, kHidden * 2);
          }
        }
        cpu_dsb_sy();
      }

      // 1b) M-RoPE positions on TPU (only for legacy non-CPU-RoPE BModels)
      if (!cpu_front) {
        if (dev_only_hist) {
          if (position < 0 || position + n > capacity) return false;
          std::vector<int32_t> h_pos(size_t(n) * 1024, 0);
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
          uint16_t* pf_cos_p = static_cast<uint16_t*>(pf_cos_vaddr);
          uint16_t* pf_sin_p = static_cast<uint16_t*>(pf_sin_vaddr);
          float c_tmp[kRopeDim], s_tmp[kRopeDim];
          uint16_t c_bf[kRopeDim], s_bf[kRopeDim];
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
              c_bf[k] = f32_to_bf16(c_tmp[k]);
              s_bf[k] = f32_to_bf16(s_tmp[k]);
            }
            std::memcpy(pf_cos_p + size_t(i) * kRopeStrideElems, c_bf, kRopeDim * 2);
            std::memcpy(pf_sin_p + size_t(i) * kRopeStrideElems, s_bf, kRopeDim * 2);
          }
          cpu_dsb_sy();
        }
      }

      const double t1 = profile ? now_us() : 0.0;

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

      if (profile) {
        const double t2 = now_us();
        std::fprintf(stderr, "[q4f-prof] prefill_chunk n=%d front_us=%.1f tpu_us=%.1f tot_us=%.1f\n",
                     n, t1 - t0, t2 - t1, t2 - t0);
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
  // Uses Host-RAM 128K KV archive + zero-copy Cached ION mmap Gather directly into hk_buf/hv_buf!
  bool step_one_qsa(int32_t tok, int patch, const float* img_embed_opt,
                    bool compute_logits, int* out_next, float* out_logits) {
    const int pos = length;
    if (pos < kQsaExactThreshold || pos >= capacity) return false;
    if (position < 0 || position >= capacity) return false;
    if (!ensure_host_kv_archived()) return false;
    if (!ensure_host_hist_synced()) return false;
    if (!ensure_qsa_compressed_upto(pos)) return false;

    const double t_step0 = profile ? now_us() : 0.0;

    // 1) Embed + PLE + M-RoPE (CPU or legacy TPU)
    if (use_cpu_ple && use_cpu_embed && use_cpu_rope) {
      if (tok < 0 || tok >= kVocab) return false;
      float h_cos[kRopeDim], h_sin[kRopeDim];
      uint16_t h_c[kRopeDim], h_s[kRopeDim];
      position = mrope.step(position, patch, h_cos, h_sin, h_c, h_s);
      cos_hist.insert(cos_hist.end(), h_cos, h_cos + kRopeDim);
      sin_hist.insert(sin_hist.end(), h_sin, h_sin + kRopeDim);

      const int32_t prev_t = ple_prev[1];
      const int32_t older_t = ple_prev[0];
      if (tok == eos_id) {
        ple_prev[0] = eos_id;
        ple_prev[1] = eos_id;
      } else {
        ple_prev[0] = ple_prev[1];
        ple_prev[1] = tok;
      }
      uint16_t h_ple[kHidden];
      ple_lookup_token_bf16(ple_hdr, ple_head_ptrs, tok, prev_t, older_t, h_ple);

      uint16_t h_emb[kHidden];
      if (patch >= 0 && img_embed_opt) {
        for (int k = 0; k < kHidden; ++k) h_emb[k] = f32_to_bf16(img_embed_opt[k]);
      } else {
        embed_unpack_row_bf16(embed_base_ptr + static_cast<size_t>(tok) * embed_hdr.row_stride, kHidden, h_emb);
      }

      tile4_row_bf16(static_cast<uint16_t*>(res0_vaddr), h_emb);
      std::memcpy(dec_ple_vaddr, h_ple, kHidden * 2);
      std::memcpy(dec_cos_vaddr, h_c, kRopeDim * 2);
      std::memcpy(dec_sin_vaddr, h_s, kRopeDim * 2);
      cpu_dsb_sy();
    } else {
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
      std::memcpy(dec_cos_vaddr, h_c, kRopeDim * 2);
      std::memcpy(dec_sin_vaddr, h_s, kRopeDim * 2);
      cpu_dsb_sy();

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
          uint16_t h_emb[kHidden];
          for (int k = 0; k < kHidden; ++k) h_emb[k] = f32_to_bf16(img_embed_opt[k]);
          tile4_row_bf16(static_cast<uint16_t*>(res0_vaddr), h_emb);
          cpu_dsb_sy();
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
        uint16_t h_emb[kHidden], h_ple0[kHidden];
        for (int k = 0; k < kHidden; ++k) {
          h_emb[k] = f32_to_bf16(row_f[k]);
          h_ple0[k] = f32_to_bf16(f_lex[k]);
        }
        tile4_row_bf16(static_cast<uint16_t*>(res0_vaddr), h_emb);
        std::memcpy(dec_ple_vaddr, h_ple0, kHidden * 2);
        cpu_dsb_sy();
      }
    }

    const uint16_t bf_zero = f32_to_bf16(0.0f);
    const uint16_t bf_neg = f32_to_bf16(-10000.0f);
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
    uint16_t new_k_row[kKvRowElems];
    uint16_t new_v_row[kKvRowElems];
    double gather_us_total = 0.0;

    for (int s = 0; s < kNumStages; ++s) {
      for (int j = 0; j < kLinearPerStage; ++j) {
        if (bm_memcpy_d2d_byte(dev, rec_backup[j], 0, rec_buf[s * 3 + j], 0, kRecElems * 2) != BM_SUCCESS) {
          return false;
        }
      }
      if (bm_thread_sync(dev) != BM_SUCCESS) return false;
      std::memcpy(dec_mask_vaddr, pass1_mask.data(), size_t(pass1_win + 1) * 2);
      cpu_dsb_sy();
      if (!launch_stage_kv(s, pass1_st, k_tmp_buf, v_tmp_buf,
                           res_buf[s & 1], res_buf[(s + 1) & 1],
                           dec_cos_bf16, dec_sin_bf16, dec_mask_bf16,
                           mixed_one_buf[s], dec_ple_bf16,
                           cb_in, cb_out, pb_in, pb_out) ||
          bm_thread_sync(dev) != BM_SUCCESS) {
        return false;
      }
      uint16_t cur_mx[kHidden];
      if (!read_cached(mixed_one_buf[s], mixed_one_vaddr[s], cur_mx, kHidden * 2)) return false;
      mixed_hist[s].insert(mixed_hist[s].end(), cur_mx, cur_mx + kHidden);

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

      // Zero-copy Cached ION mmap Gather directly from Host-RAM 128K KV archive -> hk_vaddr[s]/hv_vaddr[s]!
      const double tg0 = profile ? now_us() : 0.0;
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
      uint16_t* dst_k = static_cast<uint16_t*>(hk_vaddr[s]);
      uint16_t* dst_v = static_cast<uint16_t*>(hv_vaddr[s]);
      for (int i = 0; i < n_sel; ++i) {
        const size_t src_off = size_t(selected[i]) * kKvRowElems;
        const size_t dst_off = size_t(i) * kKvRowElems;
        std::memcpy(dst_k + dst_off, host_hk[s].data() + src_off, kKvRowBytes);
        std::memcpy(dst_v + dst_off, host_hv[s].data() + src_off, kKvRowBytes);
      }
      if (n_sel > 0) {
        const size_t gather_bytes = size_t(n_sel) * kKvRowBytes;
        if (!flush_cached(hk_buf[s], gather_bytes)) return false;
        if (!flush_cached(hv_buf[s], gather_bytes)) return false;
      }
      if (profile) gather_us_total += (now_us() - tg0);

      const int pass2_st = pick_stage_idx(s, n_sel);
      const int win2 = stage_wins[s][pass2_st];
      qsa_mask.assign(win2 + 1, bf_neg);
      for (int i = 0; i < n_sel; ++i) qsa_mask[i] = bf_zero;
      qsa_mask[win2] = bf_zero;

      for (int j = 0; j < kLinearPerStage; ++j) {
        if (bm_memcpy_d2d_byte(dev, rec_buf[s * 3 + j], 0, rec_backup[j], 0, kRecElems * 2) != BM_SUCCESS) {
          return false;
        }
      }
      if (bm_thread_sync(dev) != BM_SUCCESS) return false;
      std::memcpy(dec_mask_vaddr, qsa_mask.data(), size_t(win2 + 1) * 2);
      cpu_dsb_sy();
      if (!launch_stage_kv(s, pass2_st, k_tmp_buf, v_tmp_buf,
                           res_buf[s & 1], res_buf[(s + 1) & 1],
                           dec_cos_bf16, dec_sin_bf16, dec_mask_bf16,
                           mixed_one_buf[s], dec_ple_bf16,
                           cb_in, cb_out, pb_in, pb_out) ||
          bm_thread_sync(dev) != BM_SUCCESS) {
        return false;
      }
      if (!read_cached(k_tmp_buf, k_tmp_vaddr, new_k_row, kKvRowBytes)) return false;
      if (!read_cached(v_tmp_buf, v_tmp_vaddr, new_v_row, kKvRowBytes)) return false;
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

    bool ok = true;
    if (compute_logits) {
      if (!launch_lm_head(res_buf[kNumStages & 1]) || bm_thread_sync(dev) != BM_SUCCESS) return false;
      ok = read_logits_and_argmax(out_next, out_logits);
    }
    if (profile) {
      std::fprintf(stderr, "[q4f-prof] qsa pos=%d gather_us=%.1f tot_us=%.1f\n",
                   pos, gather_us_total, now_us() - t_step0);
    }
    return ok;
  }

  bool append(const int32_t* token_ids, int count,
              const int32_t* patches, const float* image_embeds, int num_image_embeds,
              int* out_next, float* out_logits) {
    if (failed || !token_ids || count < 1 || length + count > capacity) return false;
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

    if (use_cpu_vis_norm) {
      vision_normalize_cpu(pixels_256x1536, norm.data());
    } else {
      void* ins[1] = {const_cast<float*>(pixels_256x1536)};
      void* outs[1] = {norm.data()};
      if (!launch_host(vis_norm_net, ins, outs)) return false;
    }
    {
      void* ins[1] = {norm.data()};
      void* outs[1] = {hid_a.data()};
      if (!launch_host(vis_stem_net, ins, outs)) return false;
    }
    if (use_cpu_vis_pos) {
      vision_positions_cpu(vcos.data(), vsin.data());
    } else {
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
          if (!read_cached(hk_buf[s], hk_vaddr[s], p, kv_b)) return false;
          p += kv_b;
          if (!read_cached(hv_buf[s], hv_vaddr[s], p, kv_b)) return false;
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
    const size_t kv_dev_bytes = size_t(max_stage_win) * kKvRowBytes;
    for (int s = 0; s < kNumStages; ++s) {
      std::memset(hk_vaddr[s], 0, kv_dev_bytes);
      std::memset(hv_vaddr[s], 0, kv_dev_bytes);
      if (hdr.length > 0) {
        size_t kv_b = size_t(hdr.length) * kKvRowBytes;
        if (hdr.length <= kQsaExactThreshold) {
          host_hk[s].clear();
          host_hv[s].clear();
          std::memcpy(hk_vaddr[s], p, kv_b);
          p += kv_b;
          std::memcpy(hv_vaddr[s], p, kv_b);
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
      if (!flush_cached(hk_buf[s], kv_dev_bytes) || !flush_cached(hv_buf[s], kv_dev_bytes)) {
        failed = true;
        return false;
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
    std::memset(qsa_sel_k_vaddr, 0, size_t(qsa_max_groups) * 128 * 4);
    cpu_dsb_sy();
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
  e->profile = (std::getenv("CV84X6_Q4F_PROFILE") != nullptr && std::getenv("CV84X6_Q4F_PROFILE")[0] == '1');
  if (bm_dev_request(&e->dev, dev_id) != BM_SUCCESS) return nullptr;
  e->rt = bmrt_create(e->dev);
  if (!e->rt) return nullptr;
  bmrt_set_flags(e->rt, BM_RUNTIME_SHARE_MEM);
  if (!bmrt_load_bmodel(e->rt, path)) return nullptr;

  // Collect loaded network names up front so probing optional graphs never
  // triggers noisy `WRONG:net name:... invalid` stderr messages from libbmrt.
  std::unordered_set<std::string> net_names;
  {
    const int num_nets = bmrt_get_network_number(e->rt);
    const char** raw_names = nullptr;
    bmrt_get_network_names(e->rt, &raw_names);
    if (raw_names) {
      for (int i = 0; i < num_nets; ++i) {
        if (raw_names[i]) net_names.emplace(raw_names[i]);
      }
      std::free(raw_names);
    }
  }

  auto req_net = [&](const std::string& name) -> const bm_net_info_t* {
    const bm_net_info_t* n = net_names.count(name) ? bmrt_get_network_info(e->rt, name.c_str()) : nullptr;
    if (!n) std::fprintf(stderr, "[q4f] missing net: %s\n", name.c_str());
    return n;
  };
  auto opt_net = [&](const std::string& name) -> const bm_net_info_t* {
    return net_names.count(name) ? bmrt_get_network_info(e->rt, name.c_str()) : nullptr;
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
  e->qsa_select_net = req_net("qsa_select");
  e->vis_stem_net = req_net("qwen4_vision_stem");
  e->vis_merger_net = req_net("qwen4_vision_merger");
  if (!e->lm_head_net || !e->qsa_select_net || !e->vis_stem_net || !e->vis_merger_net) {
    return nullptr;
  }
  for (int i = 0; i < kVisionDepth; ++i) {
    e->vis_layer_net[i] = req_net("qwen4_vision_" + std::to_string(i));
    if (!e->vis_layer_net[i]) return nullptr;
  }

  e->qsa_max_groups = e->qsa_select_net->stages[0].input_shapes[1].dims[0];
  if (e->qsa_max_groups <= 0 || e->qsa_max_groups * kQsaGroup < capacity) {
    std::fprintf(stderr, "[q4f] qsa_select groups=%d too small for capacity=%d\n", e->qsa_max_groups, capacity);
    return nullptr;
  }
  e->use_lm_argmax = (e->lm_head_net->output_num >= kLmChunks + 2);

  // Auto-detect CPU vs TPU auxiliary graphs
  e->decode_prep_net = opt_net("qwen4_decode_prep");
  e->pos_net = opt_net("text_positions");
  e->embed_net = opt_net("token_embedding");
  e->ple_ids_net = opt_net("ple_ids");
  e->vis_norm_net = opt_net("vision_normalize");
  e->vis_pos_net = opt_net("vision_positions");

  e->use_cpu_rope = (!e->decode_prep_net || !e->pos_net);
  e->use_cpu_embed = (!e->embed_net);
  e->use_cpu_ple = (!e->ple_ids_net && !opt_net("ple_quad_0") && !opt_net("ple_head_00"));
  e->use_cpu_vis_norm = (!e->vis_norm_net);
  e->use_cpu_vis_pos = (!e->vis_pos_net);

  // Enforce consistent hybrid (all-CPU front-end) or legacy (all-TPU front-end)
  if ((e->use_cpu_ple || e->use_cpu_embed || e->use_cpu_rope) &&
      !(e->use_cpu_ple && e->use_cpu_embed && e->use_cpu_rope)) {
    std::fprintf(stderr, "[q4f] partial CPU front-end unsupported (ple=%d embed=%d rope=%d)\n",
                 int(e->use_cpu_ple), int(e->use_cpu_embed), int(e->use_cpu_rope));
    return nullptr;
  }

  if (e->use_cpu_rope) {
    e->mrope.init();
  } else {
    e->decode_prep_is_rope = (e->decode_prep_net->input_num == 1 && e->decode_prep_net->output_num == 4);
  }

  if (!e->use_cpu_embed) {
    e->embed_is_bf16_tiled = (e->embed_net->output_dtypes[0] == BM_BFLOAT16 && e->embed_net->stage_num >= 2 &&
                              e->embed_net->stages[0].input_shapes[0].dims[0] == 1 &&
                              e->embed_net->stages[1].input_shapes[0].dims[0] == 8);
  }

  if (!e->use_cpu_ple) {
    if (!e->ple_ids_net) return nullptr;
    e->ple_ids_two_stage = (e->ple_ids_net->stage_num >= 2 &&
                            e->ple_ids_net->stages[0].input_shapes[0].dims[0] == 1 &&
                            e->ple_ids_net->stages[1].input_shapes[0].dims[0] == 8);
    if (opt_net("ple_quad_0") != nullptr) {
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
  } else {
    // Resolve CV_Q4F_PLE_MEM = host | ion | auto (default: host)
    const std::string base_dir = dir_of_path(path);
    const std::string ple_path = base_dir + "/ple_w4.bin";
    const std::string emb_path = base_dir + "/embed_w8.bin";
    const char* env_mode = std::getenv("CV_Q4F_PLE_MEM");
    std::string mode_str = (env_mode && env_mode[0]) ? std::string(env_mode) : std::string("host");
    if (mode_str == "host") {
      e->ple_mem_mode = PleMemMode::Host;
    } else if (mode_str == "ion") {
      e->ple_mem_mode = PleMemMode::Ion;
    } else if (mode_str == "auto") {
      struct stat sp{}, se{};
      uint64_t need_bytes = (::stat(ple_path.c_str(), &sp) == 0 ? uint64_t(sp.st_size) : 0ull) +
                            (::stat(emb_path.c_str(), &se) == 0 ? uint64_t(se.st_size) : 0ull);
      uint64_t avail = read_host_mem_available_bytes();
      e->ple_mem_mode = (avail >= need_bytes + (4ull << 30)) ? PleMemMode::Host : PleMemMode::Ion;
    } else {
      std::fprintf(stderr, "[q4f] invalid CV_Q4F_PLE_MEM='%s' (expected host|ion|auto)\n", mode_str.c_str());
      return nullptr;
    }
    if (!e->load_ple_w4(ple_path, e->ple_mem_mode)) return nullptr;
    if (!e->load_embed_w8(emb_path, e->ple_mem_mode)) return nullptr;
    std::fprintf(stderr,
                 "[q4f] hybrid CPU front-end enabled: ple_mem=%s ple_bytes=%llu embed_bytes=%llu\n",
                 e->ple_mem_mode == PleMemMode::Host ? "host" : "ion",
                 static_cast<unsigned long long>(e->ple_bytes_loaded),
                 static_cast<unsigned long long>(e->embed_bytes_loaded));
  }

  // Allocate device working buffers (Tier 3 ION mmap zero-copy with strict 4KB alignment)
  bool ok = true;
  ok &= e->alloc_mapped(&e->res_buf[0], &e->res0_vaddr, kResDim * 2, /*cached=*/false);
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
    ok &= e->alloc_mapped(&e->hk_buf[s], &e->hk_vaddr[s], size_t(e->max_stage_win) * kKvRowBytes, /*cached=*/true);
    ok &= e->alloc_mapped(&e->hv_buf[s], &e->hv_vaddr[s], size_t(e->max_stage_win) * kKvRowBytes, /*cached=*/true);
    ok &= e->alloc_mapped(&e->mixed_one_buf[s], &e->mixed_one_vaddr[s], kHidden * 2, /*cached=*/true);
    if (e->use_cpu_rope || e->decode_prep_is_rope) {
      ok &= e->alloc_mapped(&e->dev_mixed_hist[s], &e->dev_mixed_hist_vaddr[s],
                            size_t(e->max_stage_win) * kHidden * 2, /*cached=*/true);
    }
  }
  if (!e->use_cpu_rope && e->decode_prep_is_rope) {
    ok &= e->alloc(&e->dev_cos_hist, size_t(e->max_stage_win) * 4096);
    ok &= e->alloc(&e->dev_sin_hist, size_t(e->max_stage_win) * 4096);
  }
  ok &= e->alloc_mapped(&e->k_tmp_buf, &e->k_tmp_vaddr, kKvRowBytes, /*cached=*/true);
  ok &= e->alloc_mapped(&e->v_tmp_buf, &e->v_tmp_vaddr, kKvRowBytes, /*cached=*/true);
  for (int i = 0; i < kLmChunks; ++i) {
    ok &= e->alloc(&e->lm_out_buf[i], kLmChunk * 2);
  }
  ok &= e->alloc_mapped(&e->lm_am_val_dev, &e->lm_am_val_vaddr, 64, /*cached=*/true);
  ok &= e->alloc_mapped(&e->lm_am_idx_dev, &e->lm_am_idx_vaddr, 64, /*cached=*/true);

  // Prefill batch buffers (WC mmap for zero-copy CPU-write-only inputs)
  e->pf_cap = 256;
  ok &= e->alloc_mapped(&e->pf_res_buf, &e->pf_res_vaddr, size_t(e->pf_cap + 8) * kResDim * 2, /*cached=*/false);
  ok &= e->alloc_mapped(&e->pf_ple_buf, &e->pf_ple_vaddr, size_t(e->pf_cap + 8) * kHidden * 2, /*cached=*/false);
  ok &= e->alloc_mapped(&e->pf_cos_buf, &e->pf_cos_vaddr, size_t(e->pf_cap) * kRopeStrideElems * 2, /*cached=*/false);
  ok &= e->alloc_mapped(&e->pf_sin_buf, &e->pf_sin_vaddr, size_t(e->pf_cap) * kRopeStrideElems * 2, /*cached=*/false);
  ok &= e->alloc_mapped(&e->pf_mask_buf, &e->pf_mask_vaddr, size_t(e->pf_cap) * kMaskStrideElems * 2, /*cached=*/false);
  if (!e->use_cpu_rope) {
    ok &= e->alloc(&e->pf_pos_cur_buf, size_t(e->pf_cap) * 4096);
    ok &= e->alloc(&e->pf_pos_cos_f32, size_t(e->pf_cap) * 256);
    ok &= e->alloc(&e->pf_pos_sin_f32, size_t(e->pf_cap) * 256);
    for (int s = 0; s < kNumStages; ++s) {
      ok &= e->alloc(&e->pf_mixed_buf[s], size_t(e->pf_cap) * kHidden * 2);
    }
  }

  // Decode aux buffers (WC mmap for CPU-written decode inputs)
  ok &= e->alloc_mapped(&e->dec_ple_bf16, &e->dec_ple_vaddr, kHidden * 2, /*cached=*/false);
  ok &= e->alloc_mapped(&e->dec_cos_bf16, &e->dec_cos_vaddr, kRopeDim * 2, /*cached=*/false);
  ok &= e->alloc_mapped(&e->dec_sin_bf16, &e->dec_sin_vaddr, kRopeDim * 2, /*cached=*/false);
  ok &= e->alloc_mapped(&e->dec_mask_bf16, &e->dec_mask_vaddr, kMaskStrideElems * 2, /*cached=*/false);
  if (!e->use_cpu_ple || !e->use_cpu_embed || !e->use_cpu_rope) {
    ok &= e->alloc(&e->tok_ids_dev, 64);
    ok &= e->alloc(&e->embed_out_dev, 8 * kResDim * 2);
    ok &= e->alloc(&e->ple_win_dev, 128);
    ok &= e->alloc(&e->ple_ids_out_dev, 16 * 8 * 4);
    if (e->use_ple_quad) {
      for (int q = 0; q < 3; ++q) ok &= e->alloc(&e->ple_quad_out_dev[q], 8 * 512 * 2);
    } else if (!e->use_cpu_ple) {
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
  }

  // QSA aux buffers (WC mmap inputs, Cached mmap outputs)
  ok &= e->alloc_mapped(&e->qsa_hidden_dev, &e->qsa_hidden_vaddr, 4 * kHidden * 4, /*cached=*/false);
  ok &= e->alloc_mapped(&e->qsa_cos_dev, &e->qsa_cos_vaddr, 4 * kRopeDim * 4, /*cached=*/false);
  ok &= e->alloc_mapped(&e->qsa_sin_dev, &e->qsa_sin_vaddr, 4 * kRopeDim * 4, /*cached=*/false);
  ok &= e->alloc_mapped(&e->qsa_queries_dev, &e->qsa_queries_vaddr, 4 * 4 * 128 * 4, /*cached=*/true);
  ok &= e->alloc_mapped(&e->qsa_comp_out_dev, &e->qsa_comp_out_vaddr, 128 * 4, /*cached=*/true);
  ok &= e->alloc_mapped(&e->qsa_sel_q_dev, &e->qsa_sel_q_vaddr, 4 * 128 * 4, /*cached=*/false);
  ok &= e->alloc_mapped(&e->qsa_sel_k_dev, &e->qsa_sel_k_vaddr, size_t(e->qsa_max_groups) * 128 * 4, /*cached=*/false);
  ok &= e->alloc_mapped(&e->qsa_sel_cnt_dev, &e->qsa_sel_cnt_vaddr, 64, /*cached=*/false);
  ok &= e->alloc_mapped(&e->qsa_sel_idx_dev, &e->qsa_sel_idx_vaddr, kQsaSelectOut * 4, /*cached=*/true);

  if (!ok || !e->reset()) return nullptr;
  // Warm up TPU instruction/kernel caches once at load time so the first user request has zero cold-kernel penalty.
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
