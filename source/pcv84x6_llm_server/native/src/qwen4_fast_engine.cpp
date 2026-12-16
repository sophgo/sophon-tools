// Zero-copy pipelined static Qwen4-35B-A3B engine:
// - Tier 1: CPU PLE BF16/W4 lookup (uint64 N-gram hash, mmap, direct I/O or ION)
// - Tier 2: CPU 1D/3D M-RoPE + CPU BF16/W8 token embedding (11-launch single-burst decode)
// - Tier 3: CV84X6 ION mmap zero-copy I/O (WC+dsb inputs, Cached+invalidate outputs, Cached+flush 128K QSA KV)
// - 100% backwards compatible with legacy 61-net (quad4) and 73-net (head16) all-TPU BModels.
#include "cv84x6_embed_table.h"
#include "cv84x6_experts.h"
#include "cv84x6_expert_routing.h"
#include "cv84x6_device.h"
#include "qwen4_fast_engine.h"
#include <bmruntime_interface.h>
#include <bmlib_runtime.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#if defined(__linux__)
#include <linux/io_uring.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <climits>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <new>
#include <numeric>
#include <string>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "qwen4_cpu_ops.hpp"
#include "qwen4_expert.hpp"

extern "C" {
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
  // Extended MYS-3393 telemetry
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
}

namespace {

using cv84x6::q4cpu::bf16_to_f32;
using cv84x6::q4cpu::cpu_dsb_sy;
using cv84x6::q4cpu::f32_to_bf16;
using cv84x6::q4cpu::kPleMaxHeads;
using cv84x6::q4cpu::kPleBf16RowStride;
using cv84x6::q4cpu::MRopeCpu;
using cv84x6::q4cpu::ple_hash_window;
using cv84x6::q4cpu::ple_lookup_token_bf16;
using cv84x6::q4cpu::ple_unpack_row_bf16;
using cv84x6::q4cpu::PleRowCache;
using cv84x6::q4cpu::PleTransTable;
using cv84x6::q4cpu::PleW4Header;
using cv84x6::q4cpu::SessionTransitionTracker;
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

inline constexpr size_t align_64(size_t n) {
  return (n + 63u) & ~size_t(63u);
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

using cv84x6::read_ion_npu_free_bytes;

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

enum class PleMemMode { Host, Ion, EmmcMmap, EmmcDirect };

// Match the host reservation in app/engine/qwen4/layout.py, including an explicit zero.
inline uint64_t ple_cache_mb() {
  constexpr uint64_t kDefault = 256;
  const char* raw = std::getenv("CV_Q4F_PLE_CACHE_MB");
  if (!raw || !*raw) return kDefault;
  char* end = nullptr;
  errno = 0;
  const auto mb = std::strtoll(raw, &end, 10);
  if (end == raw || errno == ERANGE || end[std::strspn(end, " \t\r\n\f\v")]) return kDefault;
  return mb > 0 ? static_cast<uint64_t>(mb) : 0;
}

inline const char* ple_mem_mode_name(PleMemMode m) {
  switch (m) {
    case PleMemMode::Host: return "host";
    case PleMemMode::Ion: return "ion";
    case PleMemMode::EmmcMmap: return "emmc_mmap";
    case PleMemMode::EmmcDirect: return "emmc_direct";
  }
  return "unknown";
}

// Persistent O_DIRECT pread worker pool (fallback when io_uring is unavailable or disabled).
class PleDirectPool {
 public:
  ~PleDirectPool() { close(); }

  bool open(int fd, uint64_t file_bytes, uint32_t data_offset, uint32_t row_stride,
            size_t align_bytes, int num_threads) {
    close();
    if (fd < 0) return false;
    fd_ = fd;
    file_bytes_ = file_bytes;
    data_offset_ = data_offset;
    row_stride_ = row_stride;
    align_bytes_ = (align_bytes == 512u || align_bytes == 4096u) ? align_bytes : kPageSize;
    buf_bytes_ = align_bytes_ * 2u;
    num_threads_ = std::max(1, std::min(16, num_threads));

    if (::posix_memalign(&main_buf_, kPageSize, std::max(kPageSize, buf_bytes_)) != 0 || !main_buf_) {
      close();
      return false;
    }
    stop_ = false;
    epoch_ = 0;
    const int n_workers = num_threads_ - 1;
    worker_bufs_.resize(size_t(n_workers), nullptr);
    for (int i = 0; i < n_workers; ++i) {
      if (::posix_memalign(&worker_bufs_[size_t(i)], kPageSize, std::max(kPageSize, buf_bytes_)) != 0 ||
          !worker_bufs_[size_t(i)]) {
        close();
        return false;
      }
    }
    workers_.reserve(size_t(n_workers));
    for (int i = 0; i < n_workers; ++i) {
      workers_.emplace_back(&PleDirectPool::worker_loop, this, i);
    }
    return true;
  }

  void close() {
    if (!workers_.empty()) {
      {
        std::lock_guard<std::mutex> lk(mu_);
        stop_ = true;
        ++epoch_;
      }
      cv_.notify_all();
      for (auto& th : workers_) {
        if (th.joinable()) th.join();
      }
      workers_.clear();
    }
    for (void* b : worker_bufs_) {
      if (b) std::free(b);
    }
    worker_bufs_.clear();
    if (main_buf_) {
      std::free(main_buf_);
      main_buf_ = nullptr;
    }
    fd_ = -1;  // fd is owned by PleIoBackend
    num_threads_ = 1;
  }

  int num_threads() const { return num_threads_; }

  bool read_batch(const uint32_t* global_rows, uint8_t* dst_rows, size_t count,
                  uint64_t* out_calls, uint64_t* out_bytes) {
    if (count == 0) return true;
    if (fd_ < 0) return false;
    if (num_threads_ <= 1 || count <= 1) {
      uint64_t calls = 0, bytes = 0;
      bool ok = true;
      for (size_t i = 0; i < count; ++i) {
        if (!read_one(global_rows[i], dst_rows + i * row_stride_, main_buf_, &calls, &bytes)) {
          ok = false;
        }
      }
      if (out_calls) *out_calls += calls;
      if (out_bytes) *out_bytes += bytes;
      return ok;
    }

    job_rows_ = global_rows;
    job_dst_ = dst_rows;
    job_count_ = count;
    job_next_.store(0, std::memory_order_relaxed);
    workers_done_.store(0, std::memory_order_relaxed);
    job_ok_.store(true, std::memory_order_relaxed);
    job_calls_.store(0, std::memory_order_relaxed);
    job_bytes_.store(0, std::memory_order_relaxed);

    {
      std::lock_guard<std::mutex> lk(mu_);
      ++epoch_;
    }
    cv_.notify_all();

    run_worker_slice(main_buf_);

    if (workers_done_.load(std::memory_order_acquire) < size_t(num_threads_)) {
      std::unique_lock<std::mutex> lk(done_mu_);
      done_cv_.wait(lk, [&]() { return workers_done_.load(std::memory_order_acquire) == size_t(num_threads_); });
    }
    if (out_calls) *out_calls += job_calls_.load(std::memory_order_relaxed);
    if (out_bytes) *out_bytes += job_bytes_.load(std::memory_order_relaxed);
    return job_ok_.load(std::memory_order_relaxed);
  }

 private:
  bool read_one(uint32_t global_row, uint8_t* dst_row, void* aligned_buf,
                uint64_t* calls, uint64_t* bytes) const {
    const uint64_t off = uint64_t(data_offset_) + uint64_t(global_row) * row_stride_;
    if (off + row_stride_ > file_bytes_) return false;
    const uint64_t mask = uint64_t(align_bytes_ - 1u);
    const uint64_t aligned_off = off & ~mask;
    const size_t in_blk = static_cast<size_t>(off - aligned_off);
    const size_t need_len = (in_blk + row_stride_ <= align_bytes_) ? align_bytes_ : (align_bytes_ * 2u);
    ssize_t n = ::pread(fd_, aligned_buf, need_len, static_cast<off_t>(aligned_off));
    if (n < 0 || static_cast<size_t>(n) < in_blk + row_stride_) {
      return false;
    }
    std::memcpy(dst_row, static_cast<const uint8_t*>(aligned_buf) + in_blk, row_stride_);
    *calls += 1;
    *bytes += static_cast<uint64_t>(n);
    return true;
  }

  void run_worker_slice(void* buf) {
    uint64_t local_calls = 0, local_bytes = 0;
    bool local_ok = true;
    while (true) {
      size_t idx = job_next_.fetch_add(1, std::memory_order_relaxed);
      if (idx >= job_count_) break;
      if (!read_one(job_rows_[idx], job_dst_ + idx * row_stride_, buf, &local_calls, &local_bytes)) {
        local_ok = false;
      }
    }
    if (local_calls) job_calls_.fetch_add(local_calls, std::memory_order_relaxed);
    if (local_bytes) job_bytes_.fetch_add(local_bytes, std::memory_order_relaxed);
    if (!local_ok) job_ok_.store(false, std::memory_order_relaxed);
    // Publish errors and counters before permitting the next batch to reuse
    // job_* fields. Every participant must have left the claim loop.
    if (workers_done_.fetch_add(1, std::memory_order_acq_rel) + 1 == size_t(num_threads_)) {
      std::lock_guard<std::mutex> lk(done_mu_);
      done_cv_.notify_one();
    }
  }

  void worker_loop(int wid) {
    uint64_t seen = 0;
    void* buf = worker_bufs_[size_t(wid)];
    while (true) {
      {
        std::unique_lock<std::mutex> lk(mu_);
        cv_.wait(lk, [&]() { return epoch_ != seen; });
        seen = epoch_;
        if (stop_) return;
      }
      run_worker_slice(buf);
    }
  }

  int fd_ = -1;
  uint64_t file_bytes_ = 0;
  uint32_t data_offset_ = 0;
  uint32_t row_stride_ = 0;
  size_t align_bytes_ = kPageSize;
  size_t buf_bytes_ = kPageSize * 2u;
  int num_threads_ = 1;
  void* main_buf_ = nullptr;
  std::vector<void*> worker_bufs_;
  std::vector<std::thread> workers_;
  std::mutex mu_;
  std::condition_variable cv_;
  std::mutex done_mu_;
  std::condition_variable done_cv_;
  uint64_t epoch_ = 0;
  bool stop_ = false;
  const uint32_t* job_rows_ = nullptr;
  uint8_t* job_dst_ = nullptr;
  size_t job_count_ = 0;
  std::atomic<size_t> job_next_{0};
  std::atomic<size_t> workers_done_{0};
  std::atomic<bool> job_ok_{true};
  std::atomic<uint64_t> job_calls_{0};
  std::atomic<uint64_t> job_bytes_{0};
};

// Zero-dependency direct-syscall Linux io_uring batch reader for O_DIRECT PLE reads.
// Submits all misses in a single io_uring_enter syscall (no pthread/condvar wake jitter).
class PleIoUring {
 public:
  static constexpr uint32_t kRingDepth = 64u;
  static constexpr size_t kSlotBufBytes = 8192u;  // holds up to 2 x 4096B (or 2 x 512B)

  ~PleIoUring() { close(); }

  bool open(int fd, uint64_t file_bytes, uint32_t data_offset, uint32_t row_stride, size_t align_bytes) {
    close();
#if defined(__linux__) && defined(__NR_io_uring_setup) && defined(__NR_io_uring_enter)
    if (fd < 0) return false;
    struct io_uring_params p{};
    int rfd = static_cast<int>(::syscall(__NR_io_uring_setup, kRingDepth, &p));
    if (rfd < 0) return false;

    size_t sring_sz = p.sq_off.array + p.sq_entries * sizeof(uint32_t);
    size_t cring_sz = p.cq_off.cqes + p.cq_entries * sizeof(struct io_uring_cqe);
    bool single_mmap = (p.features & IORING_FEAT_SINGLE_MMAP) != 0;
    if (single_mmap) {
      if (cring_sz > sring_sz) sring_sz = cring_sz;
      cring_sz = sring_sz;
    }

    void* sq_ptr = ::mmap(nullptr, sring_sz, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, rfd, IORING_OFF_SQ_RING);
    if (sq_ptr == MAP_FAILED) {
      ::close(rfd);
      return false;
    }
    void* cq_ptr = sq_ptr;
    if (!single_mmap) {
      cq_ptr = ::mmap(nullptr, cring_sz, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, rfd, IORING_OFF_CQ_RING);
      if (cq_ptr == MAP_FAILED) {
        ::munmap(sq_ptr, sring_sz);
        ::close(rfd);
        return false;
      }
    }
    size_t sqes_sz = p.sq_entries * sizeof(struct io_uring_sqe);
    void* sqes_ptr = ::mmap(nullptr, sqes_sz, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, rfd, IORING_OFF_SQES);
    if (sqes_ptr == MAP_FAILED) {
      if (!single_mmap) ::munmap(cq_ptr, cring_sz);
      ::munmap(sq_ptr, sring_sz);
      ::close(rfd);
      return false;
    }
    void* slab = nullptr;
    if (::posix_memalign(&slab, kPageSize, size_t(p.sq_entries) * kSlotBufBytes) != 0 || !slab) {
      ::munmap(sqes_ptr, sqes_sz);
      if (!single_mmap) ::munmap(cq_ptr, cring_sz);
      ::munmap(sq_ptr, sring_sz);
      ::close(rfd);
      return false;
    }

    fd_ = fd;
    ring_fd_ = rfd;
    file_bytes_ = file_bytes;
    data_offset_ = data_offset;
    row_stride_ = row_stride;
    align_bytes_ = (align_bytes == 512u || align_bytes == 4096u) ? align_bytes : kPageSize;
    sq_entries_ = p.sq_entries;
    sq_ring_ptr_ = sq_ptr;
    sq_ring_sz_ = sring_sz;
    cq_ring_ptr_ = cq_ptr;
    cq_ring_sz_ = cring_sz;
    single_mmap_ = single_mmap;
    sqes_ = static_cast<struct io_uring_sqe*>(sqes_ptr);
    sqes_sz_ = sqes_sz;
    slab_ = static_cast<uint8_t*>(slab);

    uint8_t* sqb = static_cast<uint8_t*>(sq_ptr);
    uint8_t* cqb = static_cast<uint8_t*>(cq_ptr);
    sq_head_ = reinterpret_cast<uint32_t*>(sqb + p.sq_off.head);
    sq_tail_ = reinterpret_cast<uint32_t*>(sqb + p.sq_off.tail);
    sq_ring_mask_ = *reinterpret_cast<uint32_t*>(sqb + p.sq_off.ring_mask);
    sq_array_ = reinterpret_cast<uint32_t*>(sqb + p.sq_off.array);

    cq_head_ = reinterpret_cast<uint32_t*>(cqb + p.cq_off.head);
    cq_tail_ = reinterpret_cast<uint32_t*>(cqb + p.cq_off.tail);
    cq_ring_mask_ = *reinterpret_cast<uint32_t*>(cqb + p.cq_off.ring_mask);
    cqes_ = reinterpret_cast<struct io_uring_cqe*>(cqb + p.cq_off.cqes);
    return true;
#else
    (void)fd;
    (void)file_bytes;
    (void)data_offset;
    (void)row_stride;
    (void)align_bytes;
    return false;
#endif
  }

  void close() {
#if defined(__linux__) && defined(__NR_io_uring_setup) && defined(__NR_io_uring_enter)
    if (slab_) {
      std::free(slab_);
      slab_ = nullptr;
    }
    if (sqes_) {
      ::munmap(sqes_, sqes_sz_);
      sqes_ = nullptr;
      sqes_sz_ = 0;
    }
    if (cq_ring_ptr_ && !single_mmap_) {
      ::munmap(cq_ring_ptr_, cq_ring_sz_);
    }
    cq_ring_ptr_ = nullptr;
    cq_ring_sz_ = 0;
    if (sq_ring_ptr_) {
      ::munmap(sq_ring_ptr_, sq_ring_sz_);
      sq_ring_ptr_ = nullptr;
      sq_ring_sz_ = 0;
    }
    if (ring_fd_ >= 0) {
      ::close(ring_fd_);
      ring_fd_ = -1;
    }
#endif
    fd_ = -1;
    sq_entries_ = 0;
  }

  bool is_open() const { return ring_fd_ >= 0; }

  bool read_batch(const uint32_t* global_rows, uint8_t* dst_rows, size_t count,
                  uint64_t* out_calls, uint64_t* out_bytes) {
    if (count == 0) return true;
#if defined(__linux__) && defined(__NR_io_uring_setup) && defined(__NR_io_uring_enter)
    if (ring_fd_ < 0 || fd_ < 0) return false;
    const uint64_t mask = uint64_t(align_bytes_ - 1u);
    const size_t max_batch = std::min<size_t>(sq_entries_, kRingDepth);
    size_t in_blk_arr[kRingDepth];
    size_t dst_idx_arr[kRingDepth];

    uint64_t total_calls = 0;
    uint64_t total_bytes = 0;
    bool all_ok = true;

    size_t offset = 0;
    while (offset < count) {
      const size_t chunk = std::min(max_batch, count - offset);
      uint32_t tail = __atomic_load_n(sq_tail_, __ATOMIC_RELAXED);
      size_t submitted_in_chunk = 0;
      for (size_t i = 0; i < chunk; ++i) {
        const uint32_t grow = global_rows[offset + i];
        const uint64_t off = uint64_t(data_offset_) + uint64_t(grow) * row_stride_;
        if (off + row_stride_ > file_bytes_) {
          all_ok = false;
          continue;
        }
        const uint64_t aligned_off = off & ~mask;
        const size_t in_blk = static_cast<size_t>(off - aligned_off);
        const size_t need_len = (in_blk + row_stride_ <= align_bytes_) ? align_bytes_ : (align_bytes_ * 2u);
        const uint32_t slot = static_cast<uint32_t>(submitted_in_chunk);
        in_blk_arr[slot] = in_blk;
        dst_idx_arr[slot] = offset + i;

        const uint32_t idx = tail & sq_ring_mask_;
        struct io_uring_sqe& sqe = sqes_[idx];
        std::memset(&sqe, 0, sizeof(sqe));
        sqe.opcode = IORING_OP_READ;
        sqe.fd = fd_;
        sqe.off = aligned_off;
        sqe.addr = reinterpret_cast<uintptr_t>(slab_ + size_t(slot) * kSlotBufBytes);
        sqe.len = static_cast<uint32_t>(need_len);
        sqe.user_data = static_cast<uint64_t>(slot);
        sq_array_[idx] = idx;
        ++tail;
        ++submitted_in_chunk;
      }
      if (submitted_in_chunk == 0) {
        offset += chunk;
        continue;
      }
      __atomic_store_n(sq_tail_, tail, __ATOMIC_RELEASE);

      // Submit all SQEs and wait for all completions (handling EINTR and partial submissions).
      size_t to_submit = submitted_in_chunk;
      size_t reaped = 0;
      while (reaped < submitted_in_chunk) {
        const unsigned int need_min = static_cast<unsigned int>(submitted_in_chunk - reaped);
        int ret = static_cast<int>(::syscall(
            __NR_io_uring_enter, ring_fd_,
            static_cast<unsigned int>(to_submit), need_min,
            static_cast<unsigned int>(IORING_ENTER_GETEVENTS), nullptr, 0));
        if (ret < 0) {
          if (errno == EINTR) continue;
          all_ok = false;
          break;
        }
        if (to_submit > 0) {
          to_submit = (static_cast<size_t>(ret) >= to_submit) ? 0 : (to_submit - static_cast<size_t>(ret));
        }

        uint32_t head = __atomic_load_n(cq_head_, __ATOMIC_RELAXED);
        uint32_t cq_t = __atomic_load_n(cq_tail_, __ATOMIC_ACQUIRE);
        while (head != cq_t) {
          const struct io_uring_cqe& cqe = cqes_[head & cq_ring_mask_];
          const uint32_t slot = static_cast<uint32_t>(cqe.user_data);
          if (slot < submitted_in_chunk) {
            const size_t in_blk = in_blk_arr[slot];
            if (cqe.res < 0 || static_cast<size_t>(cqe.res) < in_blk + row_stride_) {
              all_ok = false;
            } else {
              std::memcpy(dst_rows + dst_idx_arr[slot] * row_stride_,
                          slab_ + size_t(slot) * kSlotBufBytes + in_blk,
                          row_stride_);
              total_calls += 1;
              total_bytes += static_cast<uint64_t>(cqe.res);
            }
          }
          ++head;
          ++reaped;
        }
        __atomic_store_n(cq_head_, head, __ATOMIC_RELEASE);
      }
      offset += chunk;
    }

    if (out_calls) *out_calls += total_calls;
    if (out_bytes) *out_bytes += total_bytes;
    return all_ok;
#else
    (void)global_rows;
    (void)dst_rows;
    (void)out_calls;
    (void)out_bytes;
    return false;
#endif
  }

 private:
  int fd_ = -1;
  int ring_fd_ = -1;
  uint64_t file_bytes_ = 0;
  uint32_t data_offset_ = 0;
  uint32_t row_stride_ = 0;
  size_t align_bytes_ = kPageSize;
  uint32_t sq_entries_ = 0;
  void* sq_ring_ptr_ = nullptr;
  size_t sq_ring_sz_ = 0;
  void* cq_ring_ptr_ = nullptr;
  size_t cq_ring_sz_ = 0;
  bool single_mmap_ = false;
#if defined(__linux__)
  struct io_uring_sqe* sqes_ = nullptr;
  struct io_uring_cqe* cqes_ = nullptr;
#endif
  size_t sqes_sz_ = 0;
  uint8_t* slab_ = nullptr;
  uint32_t* sq_head_ = nullptr;
  uint32_t* sq_tail_ = nullptr;
  uint32_t sq_ring_mask_ = 0;
  uint32_t* sq_array_ = nullptr;
  uint32_t* cq_head_ = nullptr;
  uint32_t* cq_tail_ = nullptr;
  uint32_t cq_ring_mask_ = 0;
};

// Unified O_DIRECT batch reader: selects io_uring (preferred, 1 syscall/batch) or PleDirectPool fallback,
// and probes 512B vs 4096B O_DIRECT alignment cleanly.
class PleIoBackend {
 public:
  ~PleIoBackend() { close(); }

  bool open(const std::string& path, uint64_t file_bytes, uint32_t data_offset, uint32_t row_stride,
            int num_threads, size_t requested_align, const std::string& backend_pref) {
    close();
    int flags = O_RDONLY;
#ifdef O_DIRECT
    flags |= O_DIRECT;
#endif
    fd_ = ::open(path.c_str(), flags);
    if (fd_ < 0) {
      const char* allow = std::getenv("CV_Q4F_ALLOW_NONDIRECT");
      if (allow && std::strcmp(allow, "1") == 0) {
        fd_ = ::open(path.c_str(), O_RDONLY);
      }
    }
    if (fd_ < 0) {
      std::fprintf(stderr, "[q4f] O_DIRECT open failed for %s\n", path.c_str());
      return false;
    }

    size_t align = (requested_align == 512u || requested_align == 4096u) ? requested_align : 512u;
    if (align == 512u && file_bytes >= 512u) {
      void* probe = nullptr;
      if (::posix_memalign(&probe, kPageSize, kPageSize) == 0 && probe) {
        ssize_t r = ::pread(fd_, probe, 512u, 0);
        if (r < 0 && errno == EINVAL) {
          align = kPageSize;
        }
        std::free(probe);
      }
    }
    align_bytes_ = align;

    const bool want_uring = (backend_pref != "pread" && backend_pref != "pool");
    if (want_uring && uring_.open(fd_, file_bytes, data_offset, row_stride, align_bytes_)) {
      use_uring_ = true;
      return true;
    }
    use_uring_ = false;
    if (!pool_.open(fd_, file_bytes, data_offset, row_stride, align_bytes_, num_threads)) {
      close();
      return false;
    }
    return true;
  }

  void close() {
    uring_.close();
    pool_.close();
    if (fd_ >= 0) {
      ::close(fd_);
      fd_ = -1;
    }
    use_uring_ = false;
  }

  bool is_open() const { return fd_ >= 0; }
  bool using_io_uring() const { return use_uring_; }
  size_t align_bytes() const { return align_bytes_; }
  int num_threads() const { return use_uring_ ? 1 : pool_.num_threads(); }

  bool read_batch(const uint32_t* global_rows, uint8_t* dst_rows, size_t count,
                  uint64_t* out_calls, uint64_t* out_bytes) {
    if (count == 0) return true;
    if (use_uring_) {
      return uring_.read_batch(global_rows, dst_rows, count, out_calls, out_bytes);
    }
    return pool_.read_batch(global_rows, dst_rows, count, out_calls, out_bytes);
  }

 private:
  int fd_ = -1;
  bool use_uring_ = false;
  size_t align_bytes_ = 512u;
  PleIoUring uring_{};
  PleDirectPool pool_{};
};

struct FastEngine : cv84x6::ExpertBanks<kNumStages * 4> {
  int eos_id = 248044;
  int capacity = 2304;
  int max_stage_win = 2304;
  int qsa_max_groups = 576;
  bool failed = false;
  bool hw_fault = false;
  bool trace = false;
  bool sync_each = false;
  bool profile = false;
  bool profile_ops = false;

  // Feature flags auto-detected from loaded BModel (supports 51-net CPU-PLE, 61-net quad4, 73-net head16)
  bool use_cpu_ple = false;
  bool use_cpu_embed = false;
  bool use_cpu_rope = false;
  bool use_cpu_vis_norm = false;
  bool use_cpu_vis_pos = false;
  bool use_ple_quad = false;
  bool embed_is_bf16_tiled = false;
  bool decode_prep_is_rope = false;
  bool ple_ids_two_stage = false;
  bool conv_is_channel_last = false;
  bool conv_packed = false;
  bool use_batched_prefill = false;
  bool use_decoupled_pf = false;
  bool use_expert_mlp_moe = false;
  bool has_split_fa = false;
  bool has_batched_qsa = false;
  // P1 O6/O7/O9/O10 capabilities
  bool use_shift_stage = false;
  bool qsa_group_is_bf16 = false;
  bool qsa_group_cs_is_bf16 = false;
  bool qsa_score_is_bf16 = false;
  bool qsa_score_output_is_bf16 = false;
  int topk_mt_threads = 0;  // 0=auto (NEON 1T<8K, 2T@8K+, 4T@16K+), override via CV_Q4F_TOPK_THREADS
  bool log_qsa_overlap = false;  // CV_Q4F_LOG_QSA_OVERLAP=1 (diagnostic overlap-rate probe)
  std::vector<int32_t> qsa_prev_top[kNumStages];
  bool exp_direct = false;
  const bm_net_info_t* direct_mlp[cv84x6::q4expert::kMaxWidth + 1]{};
  cv84x6::q4expert::Stages direct_sizes;
  cv84x6::experts::StageIndex expert_index;
  int direct_launch_rows = 320;
  bool ion_kv_default_enabled = false;
  int tpu_row_gather_mode = 0;  // 0=off, 1=wave0, 2=all
  int pf_max_len = 0;
  int pf_moe_max_len = 0;
  int pf_moe_expert_cap = 16;
  int pf_exp_max_len = 0;
  int pf_fa_max_mq = 0;
  int pf_fa_max_mk = 0;
  int qsa_group_batch_len = 0;
  int qsa_group_q1_stage = -1;  // Tier-2 Stage 2 (N=1 Q-only) for grp_row in {0,1,2}
  int qsa_score_max_gpad = 0;
  int kv_dev_cap = 2304;
  std::vector<int> pf_lens;
  std::vector<int> pf_gdn_lens;
  std::vector<int> pf_moe_lens;
  std::vector<int> pf_exp_lens;
  std::vector<int> pf_exp_2x_lens;
  std::vector<int> pf_exp_4x_lens;
  std::vector<int> pf_row_gather_lens;
  std::vector<std::pair<int, int>> pf_fa_configs;
  std::vector<std::pair<int, int>> qsa_score_configs;
  std::vector<std::pair<int, int>> qsa_kv_gather_configs;  // (G_arch, N)
  std::vector<int> qsa_kv_gather_arch_groups;              // sorted unique G_arch values
  PleMemMode ple_mem_mode = PleMemMode::Host;

  // CPU Tier 1 & Tier 2 tables (strictly INT4 PLE4 + W8 Embed; zero INT3 code)
  PleW4Header ple_hdr{};
  const uint8_t* ple_head_ptrs[kPleMaxHeads]{};
  void* ple_host_mmap = nullptr;
  size_t ple_host_mmap_size = 0;
  bm_device_mem_t ple_ion_mem[kPleMaxHeads]{};
  uint64_t ple_bytes_loaded = 0;
  PleRowCache ple_row_cache{};
  bm_device_mem_t ple_cache_vpp{};
  PleIoBackend fg_ple_io{};
  PleIoBackend bg_ple_io{};
  PleTransTable ple_trans_table{};
  SessionTransitionTracker session_trans{};
  CvQ4fPleStats ple_stats{};

  // Optimization toggles & config (env-controllable for clean ablations)
  bool prefill_async_enabled = true;
  bool prefill_lba_sort = true;
  bool l0_ple_overlap_enabled = true;
  bool spec_prefetch_enabled = false;
  double spec_budget_ms = 16.0;
  int spec_topk = 6;
  std::string hot_cache_path;
  bool hot_cache_auto_save = false;
  uint64_t hot_cache_save_max_bytes = 128ull * 1024ull * 1024ull;

  // Bus activity coordination for cmdq_en=0 eMMC (pauses warmup during active foreground inference)
  std::atomic<int> fg_busy_count{0};
  std::atomic<int64_t> last_fg_activity_us{0};

  // Non-blocking background sequential warmup thread (1B)
  std::thread warmup_thread;
  std::atomic<bool> warmup_stop{false};
  std::atomic<bool> warmup_done{false};
  std::atomic<uint64_t> warmup_loaded_rows{0};
  std::mutex warmup_mu;
  std::condition_variable warmup_cv;

  // Persistent speculative prefetch worker thread (P2, 0..18 ms TPU compute window)
  std::thread spec_thread;
  std::mutex spec_mu;
  std::condition_variable spec_cv;
  std::mutex spec_meta_mu;
  bool spec_stop = false;
  uint64_t spec_epoch = 0;
  std::atomic<bool> spec_busy{false};
  std::atomic<bool> spec_cancel{false};
  int32_t spec_job_prev0 = 0;
  int32_t spec_job_prev1 = 0;
  int32_t spec_job_cands[12]{};
  int spec_job_num_cands = 0;
  double spec_job_start_us = 0.0;
  double spec_job_budget_us = 16000.0;
  double ema_row_us = 250.0;  // adaptive EMA of per-row eMMC read latency (us)
  // Last step's speculative prefetch tracking (for honest rescue-rate telemetry)
  int32_t spec_last_cands[12]{};
  int spec_last_num_cands = 0;
  int32_t spec_last_prev0 = -1;
  int32_t spec_last_prev1 = -1;
  std::vector<uint32_t> spec_last_fetched;
  bool spec_track_fetches = false;  // guarded by spec_meta_mu
  std::atomic<uint64_t> spec_prefetch_rows_atomic{0};
  std::atomic<uint64_t> spec_budget_cutoffs_atomic{0};
  std::atomic<uint64_t> spec_bg_calls_atomic{0};
  std::atomic<uint64_t> spec_bg_bytes_atomic{0};

  cv84x6::EmbedTable embed;

  MRopeCpu mrope{};

  // Network handles
  const bm_net_info_t* stage_net[kNumStages]{};
  const bm_net_info_t* shift_head_net = nullptr;
  const bm_net_info_t* shift_stage_net[kNumStages - 1]{};
  const bm_net_info_t* shift_tail_net = nullptr;
  std::vector<int> stage_wins[kNumStages];  // ascending FA window sizes per stage
  const bm_net_info_t* decode_prep_net = nullptr;
  const bm_net_info_t* embed_net = nullptr;
  const bm_net_info_t* pos_net = nullptr;
  const bm_net_info_t* ple_ids_net = nullptr;
  const bm_net_info_t* ple_head_net[16]{};
  const bm_net_info_t* ple_quad_net[4]{};
  const bm_net_info_t* qsa_group_net[kNumStages]{};
  const bm_net_info_t* qsa_select_net = nullptr;
  const bm_net_info_t* qsa_kv_gather_net = nullptr;
  const bm_net_info_t* vis_norm_net = nullptr;
  const bm_net_info_t* vis_pos_net = nullptr;
  const bm_net_info_t* vis_stem_net = nullptr;
  const bm_net_info_t* vis_layer_net[kVisionDepth]{};
  const bm_net_info_t* vis_merger_net = nullptr;
  // Batched static Prefill networks (optional, auto-detected)
  const bm_net_info_t* pf_layer_net[kNumStages * 4]{};
  const bm_net_info_t* pf_pre_net[kNumStages * 4]{};
  const bm_net_info_t* pf_mid_net[kNumStages * 4]{};
  const bm_net_info_t* pf_moe_net[kNumStages * 4]{};
  const bm_net_info_t* pf_expert_mlp_net = nullptr;
  const bm_net_info_t* pf_expert_mlp_2x_net = nullptr;
  const bm_net_info_t* pf_expert_mlp_4x_net = nullptr;
  const bm_net_info_t* pf_row_gather_net = nullptr;
  const bm_net_info_t* pf_gdn_net = nullptr;
  const bm_net_info_t* pf_hc_add_net = nullptr;
  const bm_net_info_t* pf_attn_pre_net[kNumStages]{};
  const bm_net_info_t* pf_attn_post_net[kNumStages]{};
  const bm_net_info_t* pf_fa_net = nullptr;
  const bm_net_info_t* qsa_score_net = nullptr;
  const bm_net_info_t* qsa_query_net[kNumStages]{};
  const bm_net_info_t* qsa_shift_net[kNumStages]{};
  const bm_net_info_t* qsa_fa_net = nullptr;

  // All engine-owned (shared across slots) device buffers for clean teardown
  std::vector<MappedDevMem> owned_mapped;
  std::vector<bm_device_mem_t> owned_mems;

  // P1 O6/O7 shared scratch buffers (engine-owned)
  bm_device_mem_t shift_qg_buf[2]{};
  bm_device_mem_t shift_ainj_buf[2]{};
  bm_device_mem_t qsa_tail_cos_buf{};
  void* qsa_tail_cos_vaddr = nullptr;
  bm_device_mem_t qsa_tail_sin_buf{};
  void* qsa_tail_sin_vaddr = nullptr;
  bm_device_mem_t qsa_kv_idx_buf{};
  void* qsa_kv_idx_vaddr = nullptr;
  bm_device_mem_t pf_row_gather_idx_buf[2]{};
  void* pf_row_gather_idx_vaddr[2]{nullptr, nullptr};
  bm_device_mem_t pf_ple_hist_scratch[2]{};

  // Core trunk device buffers + ION mmap virtual addresses (per-slot fields owned by active SessionSlot!)
  bm_device_mem_t res_buf[2]{};
  void* res0_vaddr = nullptr;  // WC mmap (engine-owned)
  bm_device_mem_t conv_stage_buf[2][kNumStages]{};
  bm_device_mem_t conv_buf[2][kNumLinear]{};
  bm_device_mem_t rec_buf[kNumLinear]{};
  void* rec_vaddr[kNumLinear]{};                  // Cached mmap (swapped in lockstep with pf_rec_tmp_vaddr!)
  bm_device_mem_t rec_backup[kLinearPerStage]{};  // engine-owned, for legacy 2-pass exact QSA at pos >= 2051
  bm_device_mem_t ple_hist_buf[2]{};
  bm_device_mem_t hk_buf[kNumStages]{};
  bm_device_mem_t hv_buf[kNumStages]{};
  void* hk_vaddr[kNumStages]{};  // Cached mmap (bidirectional: TPU write, CPU read/gather+flush)
  void* hv_vaddr[kNumStages]{};  // Cached mmap
  bm_device_mem_t qsa_tail_mixed_buf[kNumStages]{};  // per-slot [4, 2048] bf16 partial QSA group
  void* qsa_tail_mixed_vaddr[kNumStages]{};          // Cached mmap
  int qsa_tail_valid_start = -1;
  int qsa_tail_valid_rows = 0;
  // Per-slot lazy ION-resident 128K QSA KV archive + BF16 compressed keys (allocated on demand at pos >= 2048)
  bool ion_kv_active = false;
  int ion_kv_groups_cap = 0;
  int ion_kv_archived_len = 0;
  int ion_kv_dirty_rows = 0;
  int ion_kv_zeroed_end = 0;  // [ion_kv_archived_len .. ion_kv_zeroed_end) guaranteed zeroed in ION KV archive
  bm_device_mem_t ion_hk_arch[kNumStages]{};
  bm_device_mem_t ion_hv_arch[kNumStages]{};
  bm_device_mem_t ion_qsa_keys[kNumStages]{};
  void* ion_qsa_keys_vaddr[kNumStages]{};
  int ion_qsa_keys_cap = 0;
  int ion_qsa_keys_synced = 0;
  // Per-slot ION allocation registries (active slot's lists; swapped in O(1) on session switch)
  std::vector<MappedDevMem> slot_mapped;
  std::vector<bm_device_mem_t> slot_mems;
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

  // Prefill batch buffers (WC mmap for CPU-write-only inputs; pf_ple_buf is double-buffered for async overlap)
  bm_device_mem_t pf_res_buf{};
  bm_device_mem_t pf_ple_buf[2]{};
  bm_device_mem_t pf_cos_buf{};
  bm_device_mem_t pf_sin_buf{};
  bm_device_mem_t pf_mask_buf{};
  void* pf_res_vaddr = nullptr;
  void* pf_ple_vaddr[2]{nullptr, nullptr};
  void* pf_cos_vaddr = nullptr;
  void* pf_sin_vaddr = nullptr;
  void* pf_mask_vaddr = nullptr;
  bm_device_mem_t pf_mixed_buf[kNumStages]{};
  bm_device_mem_t pf_pos_cur_buf{};
  bm_device_mem_t pf_pos_cos_f32{};
  bm_device_mem_t pf_pos_sin_f32{};
  int pf_cap = 0;

  // Batched static Prefill device buffers (allocated only when use_batched_prefill)
  bm_device_mem_t pf_res_buf2{};
  bm_device_mem_t pf_rec_tmp{};
  void* pf_rec_tmp_vaddr = nullptr;               // Cached mmap (swapped in lockstep with rec_vaddr[lin_idx]!)
  bm_device_mem_t pf_cos_packed_buf{};
  bm_device_mem_t pf_sin_packed_buf{};
  void* pf_cos_packed_vaddr = nullptr;
  void* pf_sin_packed_vaddr = nullptr;
  bm_device_mem_t pf_gdn_tril_t{};
  bm_device_mem_t pf_gdn_tril_inc{};
  bm_device_mem_t pf_gdn_block_masks{};
  bm_device_mem_t pf_gdn_eye{};
  struct GdnSmallConsts {
    int C = 0;
    bm_device_mem_t tril_t{};
    bm_device_mem_t tril_inc{};
    bm_device_mem_t block_masks{};
    bm_device_mem_t eye{};
  };
  GdnSmallConsts pf_gdn_c4{};
  GdnSmallConsts pf_gdn_c16{};
  bm_device_mem_t pf_causal_mask128{};
  // Split-FA buffers (warm causal 0 < pos < 2051 & QSA sparse prefill)
  bm_device_mem_t pf_q_buf{};
  bm_device_mem_t pf_gate_buf{};
  bm_device_mem_t pf_ainj_buf{};
  bm_device_mem_t pf_fa_out_buf{};
  bm_device_mem_t pf_fa_mask_buf{};
  void* pf_fa_mask_vaddr = nullptr;
  size_t pf_fa_mask_stride = 0;
  int pf_fa_mask_slots = 1;
  int fa_mask_cache_mode = 0;  // 0=none, 1=causal, 2=qsa
  int fa_mask_c_pos = -1;
  int fa_mask_c_vL = -1;
  int fa_mask_c_L = -1;
  int fa_mask_q_mq = -1;
  int fa_mask_q_valid = -1;
  int fa_mask_q_mk = -1;
  // Decoupled static GDN + Cap-16 MoE scratch buffers (allocated only when use_decoupled_pf)
  bm_device_mem_t pf_res_shared_buf{};
  bm_device_mem_t pf_gdn_q_buf{};
  bm_device_mem_t pf_gdn_k_buf{};
  bm_device_mem_t pf_gdn_v_buf{};
  bm_device_mem_t pf_gdn_g_buf{};
  bm_device_mem_t pf_gdn_beta_buf{};
  bm_device_mem_t pf_gdn_core_buf{};
  bm_device_mem_t pf_mm_buf{};
  void* pf_mm_vaddr = nullptr;
  bm_device_mem_t pf_minj_buf{};
  bm_device_mem_t pf_tk_idx_buf{};
  void* pf_tk_idx_vaddr = nullptr;
  bm_device_mem_t pf_tk_w_buf{};
  void* pf_tk_w_vaddr = nullptr;
  bm_device_mem_t pf_moe_acc_buf{};
  void* pf_moe_acc_vaddr = nullptr;
  bm_device_mem_t pf_moe_mm_bin[2]{};
  void* pf_moe_mm_bin_vaddr[2]{nullptr, nullptr};
  bm_device_mem_t pf_moe_idx_bin[2]{};
  void* pf_moe_idx_bin_vaddr[2]{nullptr, nullptr};
  bm_device_mem_t pf_moe_w_bin[2]{};
  void* pf_moe_w_bin_vaddr[2]{nullptr, nullptr};
  bm_device_mem_t pf_moe_out_bin[2]{};
  void* pf_moe_out_bin_vaddr[2]{nullptr, nullptr};
  // Zero-copy A16MatMul expert MLP ping-pong wave buffers (allocated only when use_expert_mlp_moe)
  static constexpr int kDefaultExpBankRows = 6144;  // 2 x (24MB Cached X + 24MB Cached Y) = 96MB total ION
  int exp_bank_rows = kDefaultExpBankRows;
  bool exp_x_cached = true;
  bool moe_acc_cached = true;
  bool moe_async_launch = true;
  int moe_pool_threads = 0;  // 0 = auto (leave 1 core for async launcher when >= 8 cores)
  bm_device_mem_t pf_exp_x_buf[2]{};
  void* pf_exp_x_vaddr[2]{nullptr, nullptr};
  bm_device_mem_t pf_exp_y_buf[2]{};
  void* pf_exp_y_vaddr[2]{nullptr, nullptr};
  // Pre-allocated host scratch for zero-allocation MoE Prefill (avoids 40x16MB page faults/chunk!)
  std::vector<float> pf_moe_acc_f32;
  cv84x6::ExpertRouting<256, 8> routing;
  // Persistent worker thread pool (up to 8 threads on 8-core Cortex-A55 CV84X6, zero pthread_create overhead)
  struct FastPool {
    static constexpr int kMaxThreads = 8;
    int num_threads = 1;
    std::thread workers[kMaxThreads - 1];
    std::mutex mu;
    std::condition_variable cv_start;
    std::condition_variable cv_done;
    std::function<void(int, int)> fn;
    uint64_t epoch = 0;
    int job_nt = 1;
    int active = 0;
    bool stop = false;
    bool started = false;

    void init() {
      if (started) return;
      const unsigned int hw = std::thread::hardware_concurrency();
      num_threads = std::max(1, std::min(kMaxThreads, hw > 0 ? static_cast<int>(hw) : 4));
      started = true;
      for (int i = 0; i < num_threads - 1; ++i) {
        workers[i] = std::thread([this, tid = i + 1]() {
          uint64_t seen = 0;
          for (;;) {
            std::function<void(int, int)> task;
            int jnt = 1;
            {
              std::unique_lock<std::mutex> lk(mu);
              cv_start.wait(lk, [&]() { return stop || epoch != seen; });
              if (stop) return;
              seen = epoch;
              jnt = job_nt;
              task = fn;
            }
            if (tid < jnt) task(tid, jnt);
            {
              std::lock_guard<std::mutex> lk(mu);
              if (--active == 0) cv_done.notify_one();
            }
          }
        });
      }
    }

    template <typename F>
    void run_n(int req_threads, F&& f) {
      const int use_nt = started ? std::max(1, std::min(num_threads, req_threads)) : 1;
      if (!started || use_nt <= 1) {
        f(0, 1);
        return;
      }
      {
        std::lock_guard<std::mutex> lk(mu);
        fn = std::ref(f);
        job_nt = use_nt;
        active = num_threads - 1;
        ++epoch;
      }
      cv_start.notify_all();
      f(0, use_nt);
      {
        std::unique_lock<std::mutex> lk(mu);
        cv_done.wait(lk, [&]() { return active == 0; });
      }
    }

    template <typename F>
    void run(F&& f) {
      run_n(num_threads, std::forward<F>(f));
    }

    void shutdown() {
      if (!started) return;
      {
        std::lock_guard<std::mutex> lk(mu);
        stop = true;
      }
      cv_start.notify_all();
      for (int i = 0; i < num_threads - 1; ++i) {
        if (workers[i].joinable()) workers[i].join();
      }
      started = false;
    }

    ~FastPool() { shutdown(); }
  };
  FastPool pool4{};

  // Dedicated TPU wave launch+sync thread for MoE Prefill (decouples bmrt_launch_tensor_ex
  // host overhead from 7-8 core FastPool gather/reduce; calls bm_thread_sync on the SAME
  // thread that launched the wave so bmlib per-thread sync semantics are strictly honored).
  cv84x6::experts::WaveWorker moe_launcher;
  // Profile accumulators for batched prefill breakdown (printed when CV84X6_Q4F_PROFILE=1)
  double prof_moe_sync_mid_us = 0.0;
  double prof_moe_inv_mid_us = 0.0;
  double prof_moe_plan_us = 0.0;
  double prof_moe_gather0_us = 0.0;
  double prof_moe_pipe_sync_us = 0.0;
  double prof_moe_pipe_cpu_us = 0.0;
  double prof_moe_scatter_last_us = 0.0;
  double prof_moe_cvt_us = 0.0;
  double prof_pf_pre_us = 0.0;
  double prof_pf_gdn_us = 0.0;
  double prof_pf_tail_us = 0.0;
  double prof_pf_attn_pre_us = 0.0;
  double prof_pf_qsa_grp_us = 0.0;
  double prof_pf_qsa_sc_us = 0.0;
  double prof_pf_qsa_gath_us = 0.0;
  double prof_pf_fa_us = 0.0;
  double prof_pf_mid_us = 0.0;
  double prof_pf_hc_us = 0.0;
  double prof_pf_lm_us = 0.0;
  int prof_moe_calls = 0;
  int prof_moe_waves = 0;
  int prof_moe_12x_jobs = 0;
  int prof_moe_8x_jobs = 0;
  int prof_moe_4x_jobs = 0;
  int prof_moe_2x_jobs = 0;
  int prof_moe_1x_jobs = 0;

  void reset_pf_prof() {
    prof_moe_sync_mid_us = prof_moe_inv_mid_us = prof_moe_plan_us = prof_moe_gather0_us = 0.0;
    prof_moe_pipe_sync_us = prof_moe_pipe_cpu_us = prof_moe_scatter_last_us = prof_moe_cvt_us = 0.0;
    prof_pf_pre_us = prof_pf_gdn_us = prof_pf_tail_us = prof_pf_attn_pre_us = 0.0;
    prof_pf_qsa_grp_us = prof_pf_qsa_sc_us = prof_pf_qsa_gath_us = prof_pf_fa_us = 0.0;
    prof_pf_mid_us = prof_pf_hc_us = prof_pf_lm_us = 0.0;
    prof_moe_12x_jobs = prof_moe_8x_jobs = 0;
    prof_moe_calls = prof_moe_waves = prof_moe_4x_jobs = prof_moe_2x_jobs = prof_moe_1x_jobs = 0;
  }
  // Gate 2 QSA batched prefill scratch buffers (allocated only when has_batched_qsa)
  bm_device_mem_t pf_mixed_tmp_buf{};
  void* pf_mixed_tmp_vaddr = nullptr;
  bm_device_mem_t pf_k_tmp_buf{};
  void* pf_k_tmp_vaddr = nullptr;
  bm_device_mem_t pf_v_tmp_buf{};
  void* pf_v_tmp_vaddr = nullptr;
  bm_device_mem_t pf_qsa_h_buf[2]{};
  void* pf_qsa_h_vaddr[2]{nullptr, nullptr};
  bm_device_mem_t pf_qsa_cos_buf[2]{};
  void* pf_qsa_cos_vaddr[2]{nullptr, nullptr};
  bm_device_mem_t pf_qsa_sin_buf[2]{};
  void* pf_qsa_sin_vaddr[2]{nullptr, nullptr};
  bm_device_mem_t pf_qsa_q_buf{};
  bm_device_mem_t pf_qsa_k_buf[2]{};
  void* pf_qsa_k_vaddr[2]{nullptr, nullptr};
  bm_device_mem_t pf_qsa_scores_buf{};
  void* pf_qsa_scores_vaddr = nullptr;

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

  // Cached decode mask state for O9 incremental single-write mask updates
  int dec_mask_cached_slot = -1;
  int dec_mask_cached_win = -1;
  int dec_mask_cached_pos = -1;
  void invalidate_dec_mask_cache() {
    dec_mask_cached_slot = -1;
    dec_mask_cached_win = -1;
    dec_mask_cached_pos = -1;
  }

  // Exact O(G) top-K selector returning ascending sorted group indices (bit-for-bit identical tie-breaking
  // to std::iota + std::nth_element + std::sort). Vectorized with branchless ARM NEON + optional pool4
  // parallelism for large complete (16K-128K).
  std::vector<int> qsa_radix_strict;
  std::vector<int> qsa_radix_tie;
  std::vector<int> qsa_mt_strict[4];
  std::vector<int> qsa_mt_tie[4];

  int resolve_topk_threads(int complete, bool is_bf16 = false) const {
    if (!pool4.started || pool4.num_threads <= 1) return 1;
    if (topk_mt_threads > 0) {
      return std::max(1, std::min(pool4.num_threads, std::min(4, topk_mt_threads)));
    }
    // Empirically calibrated on 8-core Cortex-A55 (CV84X6): 1-pass dual-threshold NEON
    // runs in ~36 us at 64K / ~55 us at 128K on 1 thread, beating pool4 condvar wakeups (~40 us).
    if (is_bf16) return 1;
    if (complete >= 16384) return std::min(pool4.num_threads, 2);
    return 1;
  }

  void fast_top_k_sorted(const float* scores, int complete, int top_k, int32_t* out_sorted) {
    if (top_k <= 0 || complete <= 0) return;
    if (complete <= top_k) {
      for (int g = 0; g < complete; ++g) out_sorted[g] = g;
      return;
    }
    constexpr int32_t kBaseI32 = 0x38000000;  // +3.0517578e-5f
    constexpr int32_t kMaxI32 = 0x47F80000;   // kBaseI32 + (511 << 19)
    auto bucket_of = [](int32_t su) -> uint32_t {
      // Map all IEEE-754 NaNs (+NaN/-NaN) to bucket 0 so Pass 1 never inflates `above`
      // with elements that Pass 2's float comparisons reject (prevents tie-vector OOB).
      if ((static_cast<uint32_t>(su) & 0x7FFFFFFFu) > 0x7F800000u) return 0u;
      if (su <= kBaseI32) return 0u;
      if (su >= kMaxI32) return 511u;
      return static_cast<uint32_t>(su - kBaseI32) >> 19;
    };
    auto score_better = [scores](int a, int b) -> bool {
      const float sa = scores[a];
      const float sb = scores[b];
      const bool na = std::isnan(sa);
      const bool nb = std::isnan(sb);
      if (na != nb) return !na;
      if (!na && sa != sb) return sa > sb;
      return a < b;
    };
    auto hist_range = [&](int lo, int hi, uint32_t* h) {
      const int32_t* raw_i32 = reinterpret_cast<const int32_t*>(scores);
      int g = lo;
#if defined(__aarch64__)
      const int32x4_t vbase = vdupq_n_s32(kBaseI32);
      const int32x4_t vmax = vdupq_n_s32(kMaxI32);
      const uint32x4_t vabs_mask = vdupq_n_u32(0x7FFFFFFFu);
      const uint32x4_t vinf = vdupq_n_u32(0x7F800000u);
      alignas(16) uint32_t b0[4];
      alignas(16) uint32_t b1[4];
      for (; g + 8 <= hi; g += 8) {
        const int32x4_t s0 = vld1q_s32(raw_i32 + g);
        const int32x4_t s1 = vld1q_s32(raw_i32 + g + 4);
        const uint32x4_t nan0 = vcgtq_u32(vandq_u32(vreinterpretq_u32_s32(s0), vabs_mask), vinf);
        const uint32x4_t nan1 = vcgtq_u32(vandq_u32(vreinterpretq_u32_s32(s1), vabs_mask), vinf);
        const int32x4_t c0 = vbslq_s32(nan0, vbase, vminq_s32(vmaxq_s32(s0, vbase), vmax));
        const int32x4_t c1 = vbslq_s32(nan1, vbase, vminq_s32(vmaxq_s32(s1, vbase), vmax));
        vst1q_u32(b0, vshrq_n_u32(vreinterpretq_u32_s32(vsubq_s32(c0, vbase)), 19));
        vst1q_u32(b1, vshrq_n_u32(vreinterpretq_u32_s32(vsubq_s32(c1, vbase)), 19));
        ++h[b0[0]]; ++h[b0[1]]; ++h[b0[2]]; ++h[b0[3]];
        ++h[b1[0]]; ++h[b1[1]]; ++h[b1[2]]; ++h[b1[3]];
      }
#endif
      for (; g + 4 <= hi; g += 4) {
        ++h[bucket_of(raw_i32[g + 0])];
        ++h[bucket_of(raw_i32[g + 1])];
        ++h[bucket_of(raw_i32[g + 2])];
        ++h[bucket_of(raw_i32[g + 3])];
      }
      for (; g < hi; ++g) ++h[bucket_of(raw_i32[g])];
    };

    const int nt = resolve_topk_threads(complete);
    uint32_t hist[512]{};
    if (nt <= 1) {
      hist_range(0, complete, hist);
    } else {
      uint32_t local_h[4][512]{};
      pool4.run_n(nt, [&](int tid, int n) {
        const int lo = (complete * tid) / n;
        const int hi = (complete * (tid + 1)) / n;
        hist_range(lo, hi, local_h[tid]);
      });
      for (int t = 0; t < nt; ++t) {
        for (int b = 0; b < 512; ++b) hist[b] += local_h[t][b];
      }
    }

    int above = 0;
    int b_cut = 511;
    while (b_cut > 0 && above + int(hist[b_cut]) < top_k) {
      above += int(hist[b_cut]);
      --b_cut;
    }
    qsa_radix_strict.clear();
    qsa_radix_tie.clear();
    if (b_cut > 0 && b_cut < 511) {
      const int32_t lo_i = kBaseI32 + (b_cut << 19);
      const int32_t hi_i = kBaseI32 + ((b_cut + 1) << 19);
      float lo_f = 0.0f, hi_f = 0.0f;
      std::memcpy(&lo_f, &lo_i, 4);
      std::memcpy(&hi_f, &hi_i, 4);
      auto scan_mid = [&](int lo, int hi, std::vector<int>& out_s, std::vector<int>& out_t) {
        int g = lo;
#if defined(__aarch64__)
        const float32x4_t vlo = vdupq_n_f32(lo_f);
        for (; g + 8 <= hi; g += 8) {
          const float32x4_t v0 = vld1q_f32(scores + g);
          const float32x4_t v1 = vld1q_f32(scores + g + 4);
          const uint32x4_t m0 = vcgeq_f32(v0, vlo);
          const uint32x4_t m1 = vcgeq_f32(v1, vlo);
          if (vmaxvq_u32(vorrq_u32(m0, m1)) == 0u) continue;
          if (vmaxvq_u32(m0) != 0u) {
            for (int k = 0; k < 4; ++k) {
              const float s = scores[g + k];
              if (s >= hi_f) out_s.push_back(g + k);
              else if (s >= lo_f) out_t.push_back(g + k);
            }
          }
          if (vmaxvq_u32(m1) != 0u) {
            for (int k = 4; k < 8; ++k) {
              const float s = scores[g + k];
              if (s >= hi_f) out_s.push_back(g + k);
              else if (s >= lo_f) out_t.push_back(g + k);
            }
          }
        }
#endif
        for (; g < hi; ++g) {
          const float s = scores[g];
          if (s >= hi_f) out_s.push_back(g);
          else if (s >= lo_f) out_t.push_back(g);
        }
      };
      if (nt <= 1) {
        scan_mid(0, complete, qsa_radix_strict, qsa_radix_tie);
      } else {
        for (int t = 0; t < nt; ++t) {
          qsa_mt_strict[t].clear();
          qsa_mt_tie[t].clear();
          if (int(qsa_mt_strict[t].capacity()) < top_k) qsa_mt_strict[t].reserve(size_t(top_k));
          if (int(qsa_mt_tie[t].capacity()) < top_k) qsa_mt_tie[t].reserve(size_t(top_k));
        }
        pool4.run_n(nt, [&](int tid, int n) {
          const int lo = (complete * tid) / n;
          const int hi = (complete * (tid + 1)) / n;
          scan_mid(lo, hi, qsa_mt_strict[tid], qsa_mt_tie[tid]);
        });
        for (int t = 0; t < nt; ++t) {
          qsa_radix_strict.insert(qsa_radix_strict.end(), qsa_mt_strict[t].begin(), qsa_mt_strict[t].end());
          qsa_radix_tie.insert(qsa_radix_tie.end(), qsa_mt_tie[t].begin(), qsa_mt_tie[t].end());
        }
      }
    } else if (b_cut == 511) {
      float max_f = 0.0f;
      std::memcpy(&max_f, &kMaxI32, 4);
      for (int g = 0; g < complete; ++g) {
        if (scores[g] >= max_f) qsa_radix_tie.push_back(g);
      }
    } else {
      const int32_t hi_i = kBaseI32 + (1 << 19);
      float hi_f = 0.0f;
      std::memcpy(&hi_f, &hi_i, 4);
      for (int g = 0; g < complete; ++g) {
        if (scores[g] >= hi_f) qsa_radix_strict.push_back(g);
        else qsa_radix_tie.push_back(g);
      }
    }
    const int n_strict = static_cast<int>(qsa_radix_strict.size());
    const int need = top_k - n_strict;
    if (n_strict > top_k || need < 0 || need > static_cast<int>(qsa_radix_tie.size())) {
      qsa_radix_tie.resize(size_t(complete));
      for (int g = 0; g < complete; ++g) qsa_radix_tie[size_t(g)] = g;
      std::nth_element(qsa_radix_tie.begin(), qsa_radix_tie.begin() + top_k, qsa_radix_tie.end(),
                       score_better);
      std::sort(qsa_radix_tie.begin(), qsa_radix_tie.begin() + top_k);
      for (int g = 0; g < top_k; ++g) out_sorted[g] = qsa_radix_tie[size_t(g)];
      return;
    }
    if (static_cast<int>(qsa_radix_tie.size()) > need) {
      std::nth_element(qsa_radix_tie.begin(), qsa_radix_tie.begin() + need, qsa_radix_tie.end(),
                       score_better);
    }
    if (need > 0) {
      std::sort(qsa_radix_tie.begin(), qsa_radix_tie.begin() + need);
    }
    int i = 0, j = 0, out_i = 0;
    const int* sp = qsa_radix_strict.data();
    const int* tp = qsa_radix_tie.data();
    while (i < n_strict && j < need) {
      out_sorted[out_i++] = (sp[i] < tp[j]) ? sp[i++] : tp[j++];
    }
    while (i < n_strict) out_sorted[out_i++] = sp[i++];
    while (j < need) out_sorted[out_i++] = tp[j++];
  }

  // Exact O(G) top-K selector over raw BF16 scores (bit-for-bit identical to converting
  // BF16->FP32 and running fast_top_k_sorted, 2x narrower NEON width = 8 elements/vector).
  void fast_top_k_sorted_bf16(const uint16_t* scores, int complete, int top_k, int32_t* out_sorted) {
    if (top_k <= 0 || complete <= 0) return;
    if (complete <= top_k) {
      for (int g = 0; g < complete; ++g) out_sorted[g] = g;
      return;
    }
    const int nt = resolve_topk_threads(complete, /*is_bf16=*/true);
    // Fast 1-pass dual-threshold NEON bitmask filter (zero 512-bucket histogram writes!):
    // ~36 us/layer (0.36 ms for 10x) at 64K and ~55 us/layer at 128K on Cortex-A55,
    // bit-for-bit identical to exact sort/nth_element; falls back to exact radix below if
    // thresholds miss (e.g. heavy ties/all-zero/adversarial distributions).
    if (nt <= 1 && complete >= top_k + 64) {
      constexpr int kSamples = 256;
      uint16_t smp[kSamples];
      const int stride = std::max(1, complete / kSamples);
      int ns = 0;
      for (int i = 0; i < complete && ns < kSamples; i += stride) {
        const uint16_t u = scores[i];
        smp[ns++] = (u <= 0x7F80u) ? u : 0u;
      }
      const int r_hi = std::min(ns - 1, std::max(0, int((int64_t(top_k) * ns * 82) / (int64_t(complete) * 100)) - 1));
      const int r_lo = std::min(ns - 1, std::max(r_hi + 1, int((int64_t(top_k) * ns * 138) / (int64_t(complete) * 100)) + 2));
      std::nth_element(smp, smp + r_lo, smp + ns, std::greater<uint16_t>());
      const uint16_t t_lo = smp[r_lo];
      std::nth_element(smp, smp + r_hi, smp + r_lo, std::greater<uint16_t>());
      const uint16_t t_hi = smp[r_hi];
      if (t_lo > 0u && t_lo <= 0x7F80u && t_hi >= t_lo) {
        qsa_radix_strict.clear();
        qsa_radix_tie.clear();
        const uint16_t range = static_cast<uint16_t>(0x7F80u - t_lo);
        int g = 0;
#if defined(__aarch64__)
        const uint16x8_t vt = vdupq_n_u16(t_lo);
        const uint16x8_t vr = vdupq_n_u16(range);
        auto emit_vec = [&](uint16x8_t m, int base) {
          uint64_t bits = vget_lane_u64(vreinterpret_u64_u8(vshrn_n_u16(m, 8)), 0);
          while (bits) {
            const int lane = __builtin_ctzll(bits) >> 3;
            bits &= ~(0xFFull << (lane << 3));
            const int idx = base + lane;
            if (scores[idx] > t_hi) qsa_radix_strict.push_back(idx);
            else qsa_radix_tie.push_back(idx);
          }
        };
        for (; g + 32 <= complete; g += 32) {
          __builtin_prefetch(scores + g + 128, 0, 0);
          const uint16x8_t u0 = vld1q_u16(scores + g);
          const uint16x8_t u1 = vld1q_u16(scores + g + 8);
          const uint16x8_t u2 = vld1q_u16(scores + g + 16);
          const uint16x8_t u3 = vld1q_u16(scores + g + 24);
          const uint16x8_t m0 = vcleq_u16(vsubq_u16(u0, vt), vr);
          const uint16x8_t m1 = vcleq_u16(vsubq_u16(u1, vt), vr);
          const uint16x8_t m2 = vcleq_u16(vsubq_u16(u2, vt), vr);
          const uint16x8_t m3 = vcleq_u16(vsubq_u16(u3, vt), vr);
          const uint16x8_t m01 = vorrq_u16(m0, m1);
          const uint16x8_t m23 = vorrq_u16(m2, m3);
          if (vmaxvq_u16(vorrq_u16(m01, m23)) == 0u) continue;
          if (vmaxvq_u16(m01) != 0u) {
            if (vmaxvq_u16(m0) != 0u) emit_vec(m0, g);
            if (vmaxvq_u16(m1) != 0u) emit_vec(m1, g + 8);
          }
          if (vmaxvq_u16(m23) != 0u) {
            if (vmaxvq_u16(m2) != 0u) emit_vec(m2, g + 16);
            if (vmaxvq_u16(m3) != 0u) emit_vec(m3, g + 24);
          }
        }
#endif
        for (; g < complete; ++g) {
          const uint16_t u = scores[g];
          if (static_cast<uint16_t>(u - t_lo) <= range) {
            if (u > t_hi) qsa_radix_strict.push_back(g);
            else qsa_radix_tie.push_back(g);
          }
        }
        auto u16_better = [scores](int a, int b) -> bool {
          const uint16_t ua = scores[a];
          const uint16_t ub = scores[b];
          return (ua != ub) ? (ua > ub) : (a < b);
        };
        const int n_strict = static_cast<int>(qsa_radix_strict.size());
        if (n_strict > top_k) {
          std::nth_element(qsa_radix_strict.begin(), qsa_radix_strict.begin() + top_k,
                           qsa_radix_strict.end(), u16_better);
          std::sort(qsa_radix_strict.begin(), qsa_radix_strict.begin() + top_k);
          for (int i = 0; i < top_k; ++i) out_sorted[i] = qsa_radix_strict[size_t(i)];
          return;
        }
        const int need = top_k - n_strict;
        if (need <= static_cast<int>(qsa_radix_tie.size())) {
          if (static_cast<int>(qsa_radix_tie.size()) > need) {
            std::nth_element(qsa_radix_tie.begin(), qsa_radix_tie.begin() + need,
                             qsa_radix_tie.end(), u16_better);
          }
          if (need > 0) std::sort(qsa_radix_tie.begin(), qsa_radix_tie.begin() + need);
          int i = 0, j = 0, out_i = 0;
          const int* sp = qsa_radix_strict.data();
          const int* tp = qsa_radix_tie.data();
          while (i < n_strict && j < need) {
            out_sorted[out_i++] = (sp[i] < tp[j]) ? sp[i++] : tp[j++];
          }
          while (i < n_strict) out_sorted[out_i++] = sp[i++];
          while (j < need) out_sorted[out_i++] = tp[j++];
          return;
        }
      }
    }
    constexpr int16_t kBaseI16 = 0x3800;  // +3.0517578e-5f
    constexpr int16_t kMaxI16 = 0x47F8;   // kBaseI16 + (511 << 3)
    auto bucket_of16 = [](uint16_t u) -> uint32_t {
      if ((u & 0x7FFFu) > 0x7F80u) return 0u;
      const int16_t su = static_cast<int16_t>(u);
      if (su <= kBaseI16) return 0u;
      if (su >= kMaxI16) return 511u;
      return static_cast<uint32_t>(int(su) - int(kBaseI16)) >> 3;
    };
    auto score_better = [scores](int a, int b) -> bool {
      const float sa = bf16_to_f32(scores[a]);
      const float sb = bf16_to_f32(scores[b]);
      const bool na = std::isnan(sa);
      const bool nb = std::isnan(sb);
      if (na != nb) return !na;
      if (!na && sa != sb) return sa > sb;
      return a < b;
    };
    auto hist_range16 = [&](int lo, int hi, uint32_t* h) {
      int g = lo;
#if defined(__aarch64__)
      const int16x8_t vbase = vdupq_n_s16(kBaseI16);
      const int16x8_t vmax = vdupq_n_s16(kMaxI16);
      const uint16x8_t vabs_mask = vdupq_n_u16(0x7FFFu);
      const uint16x8_t vinf = vdupq_n_u16(0x7F80u);
      alignas(16) uint16_t b0[8];
      alignas(16) uint16_t b1[8];
      for (; g + 16 <= hi; g += 16) {
        const uint16x8_t u0 = vld1q_u16(scores + g);
        const uint16x8_t u1 = vld1q_u16(scores + g + 8);
        const uint16x8_t nan0 = vcgtq_u16(vandq_u16(u0, vabs_mask), vinf);
        const uint16x8_t nan1 = vcgtq_u16(vandq_u16(u1, vabs_mask), vinf);
        const int16x8_t c0 = vbslq_s16(nan0, vbase, vminq_s16(vmaxq_s16(vreinterpretq_s16_u16(u0), vbase), vmax));
        const int16x8_t c1 = vbslq_s16(nan1, vbase, vminq_s16(vmaxq_s16(vreinterpretq_s16_u16(u1), vbase), vmax));
        vst1q_u16(b0, vshrq_n_u16(vreinterpretq_u16_s16(vsubq_s16(c0, vbase)), 3));
        vst1q_u16(b1, vshrq_n_u16(vreinterpretq_u16_s16(vsubq_s16(c1, vbase)), 3));
        ++h[b0[0]]; ++h[b0[1]]; ++h[b0[2]]; ++h[b0[3]];
        ++h[b0[4]]; ++h[b0[5]]; ++h[b0[6]]; ++h[b0[7]];
        ++h[b1[0]]; ++h[b1[1]]; ++h[b1[2]]; ++h[b1[3]];
        ++h[b1[4]]; ++h[b1[5]]; ++h[b1[6]]; ++h[b1[7]];
      }
#endif
      for (; g + 4 <= hi; g += 4) {
        ++h[bucket_of16(scores[g + 0])];
        ++h[bucket_of16(scores[g + 1])];
        ++h[bucket_of16(scores[g + 2])];
        ++h[bucket_of16(scores[g + 3])];
      }
      for (; g < hi; ++g) ++h[bucket_of16(scores[g])];
    };

    uint32_t hist[512]{};
    if (nt <= 1) {
      hist_range16(0, complete, hist);
    } else {
      uint32_t local_h[4][512]{};
      pool4.run_n(nt, [&](int tid, int n) {
        const int lo = (complete * tid) / n;
        const int hi = (complete * (tid + 1)) / n;
        hist_range16(lo, hi, local_h[tid]);
      });
      for (int t = 0; t < nt; ++t) {
        for (int b = 0; b < 512; ++b) hist[b] += local_h[t][b];
      }
    }

    int above = 0;
    int b_cut = 511;
    while (b_cut > 0 && above + int(hist[b_cut]) < top_k) {
      above += int(hist[b_cut]);
      --b_cut;
    }
    qsa_radix_strict.clear();
    qsa_radix_tie.clear();
    if (b_cut > 0 && b_cut < 511) {
      const int16_t lo_i = static_cast<int16_t>(int(kBaseI16) + (b_cut << 3));
      const int16_t hi_i = static_cast<int16_t>(int(kBaseI16) + ((b_cut + 1) << 3));
      auto scan_mid16 = [&](int lo, int hi, std::vector<int>& out_s, std::vector<int>& out_t) {
        int g = lo;
#if defined(__aarch64__)
        const int16x8_t vlo = vdupq_n_s16(lo_i);
        const uint16x8_t vabs_mask = vdupq_n_u16(0x7FFFu);
        const uint16x8_t vinf = vdupq_n_u16(0x7F80u);
        for (; g + 16 <= hi; g += 16) {
          const uint16x8_t u0 = vld1q_u16(scores + g);
          const uint16x8_t u1 = vld1q_u16(scores + g + 8);
          const uint16x8_t m0 = vandq_u16(vcgeq_s16(vreinterpretq_s16_u16(u0), vlo),
                                          vcleq_u16(vandq_u16(u0, vabs_mask), vinf));
          const uint16x8_t m1 = vandq_u16(vcgeq_s16(vreinterpretq_s16_u16(u1), vlo),
                                          vcleq_u16(vandq_u16(u1, vabs_mask), vinf));
          if (vmaxvq_u16(vorrq_u16(m0, m1)) == 0u) continue;
          if (vmaxvq_u16(m0) != 0u) {
            for (int k = 0; k < 8; ++k) {
              const uint16_t u = scores[g + k];
              if ((u & 0x7FFFu) > 0x7F80u) continue;
              const int16_t su = static_cast<int16_t>(u);
              if (su >= hi_i) out_s.push_back(g + k);
              else if (su >= lo_i) out_t.push_back(g + k);
            }
          }
          if (vmaxvq_u16(m1) != 0u) {
            for (int k = 8; k < 16; ++k) {
              const uint16_t u = scores[g + k];
              if ((u & 0x7FFFu) > 0x7F80u) continue;
              const int16_t su = static_cast<int16_t>(u);
              if (su >= hi_i) out_s.push_back(g + k);
              else if (su >= lo_i) out_t.push_back(g + k);
            }
          }
        }
#endif
        for (; g < hi; ++g) {
          const uint16_t u = scores[g];
          if ((u & 0x7FFFu) > 0x7F80u) continue;
          const int16_t su = static_cast<int16_t>(u);
          if (su >= hi_i) out_s.push_back(g);
          else if (su >= lo_i) out_t.push_back(g);
        }
      };
      if (nt <= 1) {
        scan_mid16(0, complete, qsa_radix_strict, qsa_radix_tie);
      } else {
        for (int t = 0; t < nt; ++t) {
          qsa_mt_strict[t].clear();
          qsa_mt_tie[t].clear();
          if (int(qsa_mt_strict[t].capacity()) < top_k) qsa_mt_strict[t].reserve(size_t(top_k));
          if (int(qsa_mt_tie[t].capacity()) < top_k) qsa_mt_tie[t].reserve(size_t(top_k));
        }
        pool4.run_n(nt, [&](int tid, int n) {
          const int lo = (complete * tid) / n;
          const int hi = (complete * (tid + 1)) / n;
          scan_mid16(lo, hi, qsa_mt_strict[tid], qsa_mt_tie[tid]);
        });
        for (int t = 0; t < nt; ++t) {
          qsa_radix_strict.insert(qsa_radix_strict.end(), qsa_mt_strict[t].begin(), qsa_mt_strict[t].end());
          qsa_radix_tie.insert(qsa_radix_tie.end(), qsa_mt_tie[t].begin(), qsa_mt_tie[t].end());
        }
      }
    } else if (b_cut == 511) {
      for (int g = 0; g < complete; ++g) {
        const uint16_t u = scores[g];
        if ((u & 0x7FFFu) <= 0x7F80u && static_cast<int16_t>(u) >= kMaxI16) {
          qsa_radix_tie.push_back(g);
        }
      }
    } else {
      const int16_t hi_i = static_cast<int16_t>(int(kBaseI16) + (1 << 3));
      for (int g = 0; g < complete; ++g) {
        const uint16_t u = scores[g];
        if ((u & 0x7FFFu) <= 0x7F80u && static_cast<int16_t>(u) >= hi_i) {
          qsa_radix_strict.push_back(g);
        } else {
          qsa_radix_tie.push_back(g);
        }
      }
    }
    const int n_strict = static_cast<int>(qsa_radix_strict.size());
    const int need = top_k - n_strict;
    if (n_strict > top_k || need < 0 || need > static_cast<int>(qsa_radix_tie.size())) {
      qsa_radix_tie.resize(size_t(complete));
      for (int g = 0; g < complete; ++g) qsa_radix_tie[size_t(g)] = g;
      std::nth_element(qsa_radix_tie.begin(), qsa_radix_tie.begin() + top_k, qsa_radix_tie.end(),
                       score_better);
      std::sort(qsa_radix_tie.begin(), qsa_radix_tie.begin() + top_k);
      for (int g = 0; g < top_k; ++g) out_sorted[g] = qsa_radix_tie[size_t(g)];
      return;
    }
    if (static_cast<int>(qsa_radix_tie.size()) > need) {
      std::nth_element(qsa_radix_tie.begin(), qsa_radix_tie.begin() + need, qsa_radix_tie.end(),
                       score_better);
    }
    if (need > 0) {
      std::sort(qsa_radix_tie.begin(), qsa_radix_tie.begin() + need);
    }
    int i = 0, j = 0, out_i = 0;
    const int* sp = qsa_radix_strict.data();
    const int* tp = qsa_radix_tie.data();
    while (i < n_strict && j < need) {
      out_sorted[out_i++] = (sp[i] < tp[j]) ? sp[i++] : tp[j++];
    }
    while (i < n_strict) out_sorted[out_i++] = sp[i++];
    while (j < need) out_sorted[out_i++] = tp[j++];
  }

  // Session state
  int length = 0;
  int position = 0;
  int conv_bank = 0;
  int ple_bank = 0;
  int ple_prev[2]{0, 0};  // [older, prev]

  // Host-side history for lazy TPU QSA & 128K Host-RAM KV archive (allocated on demand at pos >= 2051)
  static constexpr int kQsaTopGroups = kQsaBudget / kQsaGroup;  // 512

  // Paged Host-RAM KV archive (1024 rows = 1 MiB/page, divisible by kQsaGroup=4):
  // - Eliminates 16K/32K std::vector doubling realloc+copy+page-fault spikes (155-336 ms -> <0.3 ms)
  // - Guarantees every 4-row QSA block [4g..4g+4) is 100% contiguous within one page
  struct ChunkedKvArchive {
    static constexpr size_t kPageRows = 1024;
    static constexpr size_t kPageElems = kPageRows * kKvRowElems;

    std::vector<std::unique_ptr<uint16_t[]>> pages;
    size_t num_rows = 0;

    void ensure_capacity_rows(size_t target_rows) {
      const size_t need_pages = (target_rows + kPageRows - 1) / kPageRows;
      while (pages.size() < need_pages) {
        pages.push_back(std::unique_ptr<uint16_t[]>(new uint16_t[kPageElems]));
      }
    }

    void resize_rows(size_t target_rows) {
      ensure_capacity_rows(target_rows);
      num_rows = target_rows;
    }

    void clear(size_t keep_pages = 3) {
      num_rows = 0;
      if (pages.size() > keep_pages) {
        pages.resize(keep_pages);
        pages.shrink_to_fit();
      }
    }

    inline uint16_t* row_ptr(size_t row) {
      return pages[row / kPageRows].get() + (row % kPageRows) * kKvRowElems;
    }
    inline const uint16_t* row_ptr(size_t row) const {
      return pages[row / kPageRows].get() + (row % kPageRows) * kKvRowElems;
    }
    inline const uint16_t* block4_ptr(size_t g) const {
      const size_t row = g * size_t(kQsaGroup);
      return pages[row / kPageRows].get() + (row % kPageRows) * kKvRowElems;
    }

    void append_row(const uint16_t* src) {
      const size_t r = num_rows;
      ensure_capacity_rows(r + 1);
      std::memcpy(row_ptr(r), src, kKvRowBytes);
      num_rows = r + 1;
    }

    void write_rows(size_t dst_row, const void* src_bytes, size_t count_rows) {
      if (count_rows == 0) return;
      ensure_capacity_rows(dst_row + count_rows);
      const uint8_t* sp = static_cast<const uint8_t*>(src_bytes);
      size_t rem = count_rows;
      size_t r = dst_row;
      while (rem > 0) {
        const size_t p_idx = r / kPageRows;
        const size_t p_off = r % kPageRows;
        const size_t take = std::min(rem, kPageRows - p_off);
        std::memcpy(pages[p_idx].get() + p_off * kKvRowElems, sp, take * kKvRowBytes);
        sp += take * kKvRowBytes;
        r += take;
        rem -= take;
      }
      if (dst_row + count_rows > num_rows) num_rows = dst_row + count_rows;
    }

    void copy_rows_to(size_t src_row, void* dst_bytes, size_t count_rows) const {
      if (count_rows == 0) return;
      uint8_t* dp = static_cast<uint8_t*>(dst_bytes);
      size_t rem = count_rows;
      size_t r = src_row;
      while (rem > 0) {
        const size_t p_idx = r / kPageRows;
        const size_t p_off = r % kPageRows;
        const size_t take = std::min(rem, kPageRows - p_off);
        std::memcpy(dp, pages[p_idx].get() + p_off * kKvRowElems, take * kKvRowBytes);
        dp += take * kKvRowBytes;
        r += take;
        rem -= take;
      }
    }
  };

  int host_kv_len = 0;
  int hist_base = 0;
  int host_hist_synced = 0;
  ChunkedKvArchive host_hk[kNumStages];          // host_kv_len * 512 bf16 (paged 1 MiB)
  ChunkedKvArchive host_hv[kNumStages];          // host_kv_len * 512 bf16 (paged 1 MiB)
  std::vector<uint16_t> mixed_hist[kNumStages];  // (host_hist_synced - hist_base) * 2048 bf16
  std::vector<float> cos_hist;                   // (use_cpu_rope ? length : host_hist_synced) - hist_base rows * 64
  std::vector<float> sin_hist;                   // same
  std::vector<float> qsa_compressed[kNumStages]; // qsa_groups_done * 128 f32
  std::vector<uint16_t> qsa_compressed_bf16[kNumStages]; // BF16 mirror for 2x bandwidth + TPU qsa_select parity
  int qsa_groups_done = 0;

  // O2/O3/O4 optimizations (CPU NEON qsa_select, incremental gather, QSA prefill overlap, 2K snapshot pre-compress)
  bool use_tpu_qsa_select = false;
  bool use_incr_qsa_gather = true;
  bool use_qsa_pf_overlap = true;
  bool snap_precompress_enabled = true;
  bool qsa_slot_any_valid = false;
  bool qsa_slot_valid[kNumStages]{};
  int qsa_slot_group[kNumStages][kQsaTopGroups]{};
  std::vector<int16_t> qsa_group_to_slot[kNumStages];
  std::vector<float> qsa_cpu_scores;
  std::vector<int> qsa_cpu_order;

  void invalidate_qsa_slot_cache() {
    if (!qsa_slot_any_valid) return;
    qsa_slot_any_valid = false;
    for (int s = 0; s < kNumStages; ++s) {
      qsa_slot_valid[s] = false;
      std::fill(std::begin(qsa_slot_group[s]), std::end(qsa_slot_group[s]), -1);
      if (!qsa_group_to_slot[s].empty()) {
        std::fill(qsa_group_to_slot[s].begin(), qsa_group_to_slot[s].end(), int16_t(-1));
      }
    }
  }

  void ensure_qsa_compressed_rows(int s, size_t need_groups) {
    const size_t need_elems = need_groups * 128u;
    if (qsa_compressed[s].size() < need_elems) {
      if (qsa_compressed[s].capacity() < need_elems) {
        const size_t max_g = (qsa_max_groups > 0) ? size_t(qsa_max_groups) : need_groups;
        const size_t res_g = std::min(max_g, need_groups + 1024u);
        qsa_compressed[s].reserve(res_g * 128u);
        qsa_compressed_bf16[s].reserve(res_g * 128u);
      }
      qsa_compressed[s].resize(need_elems, 0.0f);
      qsa_compressed_bf16[s].resize(need_elems, 0);
    } else if (qsa_compressed_bf16[s].size() < need_elems) {
      qsa_compressed_bf16[s].resize(need_elems, 0);
    }
  }

  void sync_qsa_compressed_bf16(int s, size_t g_start, size_t n_groups) {
    if (n_groups == 0) return;
    ensure_qsa_compressed_rows(s, g_start + n_groups);
    const float* src = qsa_compressed[s].data() + g_start * 128u;
    uint16_t* dst = qsa_compressed_bf16[s].data() + g_start * 128u;
    const size_t n = n_groups * 128u;
#if defined(__aarch64__)
    for (size_t i = 0; i < n; i += 4) {
      vst1_u16(dst + i, cv84x6::q4cpu::f32x4_to_bf16x4_tpu(vld1q_f32(src + i)));
    }
#else
    for (size_t i = 0; i < n; ++i) dst[i] = f32_to_bf16(src[i]);
#endif
  }

  // Host scratch

  // O10: Multi-slot zero-copy ION SessionSlot (pointer swap < 0.01 ms, 0 D2D copy, 0 leak on destroy)
  struct SessionSlot {
    int length = 0;
    int position = 0;
    int conv_bank = 0;
    int ple_bank = 0;
    int ple_prev[2]{0, 0};
    SessionTransitionTracker session_trans{};

    bm_device_mem_t conv_stage_buf[2][kNumStages]{};
    bm_device_mem_t conv_buf[2][kNumLinear]{};
    bm_device_mem_t rec_buf[kNumLinear]{};
    void* rec_vaddr[kNumLinear]{};
    bm_device_mem_t pf_rec_tmp{};
    void* pf_rec_tmp_vaddr = nullptr;
    bm_device_mem_t ple_hist_buf[2]{};
    bm_device_mem_t hk_buf[kNumStages]{};
    bm_device_mem_t hv_buf[kNumStages]{};
    void* hk_vaddr[kNumStages]{};
    void* hv_vaddr[kNumStages]{};
    bm_device_mem_t dev_mixed_hist[kNumStages]{};
    void* dev_mixed_hist_vaddr[kNumStages]{};
    bm_device_mem_t dev_cos_hist{};
    bm_device_mem_t dev_sin_hist{};
    bm_device_mem_t qsa_tail_mixed_buf[kNumStages]{};
    void* qsa_tail_mixed_vaddr[kNumStages]{};
    int qsa_tail_valid_start = -1;
    int qsa_tail_valid_rows = 0;

    bool ion_kv_active = false;
    int ion_kv_groups_cap = 0;
    int ion_kv_archived_len = 0;
    int ion_kv_dirty_rows = 0;
    int ion_kv_zeroed_end = 0;
    bm_device_mem_t ion_hk_arch[kNumStages]{};
    bm_device_mem_t ion_hv_arch[kNumStages]{};
    bm_device_mem_t ion_qsa_keys[kNumStages]{};
    void* ion_qsa_keys_vaddr[kNumStages]{};
    int ion_qsa_keys_cap = 0;
    int ion_qsa_keys_synced = 0;

    int host_kv_len = 0;
    int hist_base = 0;
    int host_hist_synced = 0;
    int qsa_groups_done = 0;
    ChunkedKvArchive host_hk[kNumStages];
    ChunkedKvArchive host_hv[kNumStages];
    std::vector<uint16_t> mixed_hist[kNumStages];
    std::vector<float> cos_hist;
    std::vector<float> sin_hist;
    std::vector<float> qsa_compressed[kNumStages];
    std::vector<uint16_t> qsa_compressed_bf16[kNumStages];
    bool qsa_slot_any_valid = false;
    bool qsa_slot_valid[kNumStages]{};
    int qsa_slot_group[kNumStages][kQsaTopGroups]{};
    std::vector<int16_t> qsa_group_to_slot[kNumStages];

    std::vector<MappedDevMem> slot_mapped;
    std::vector<bm_device_mem_t> slot_mems;
  };
  std::unordered_map<int, std::unique_ptr<SessionSlot>> slots;
  int active_slot_id = -1;
  int next_slot_id = 1;

  bool alloc_raw(std::vector<bm_device_mem_t>& reg, bm_device_mem_t* out, size_t bytes) {
    if (bm_malloc_device_byte(dev, out, static_cast<unsigned int>(bytes)) != BM_SUCCESS) {
      return false;
    }
    reg.push_back(*out);
    return true;
  }

  bool alloc_mapped_raw(std::vector<MappedDevMem>& reg, bm_device_mem_t* out, void** vaddr_out,
                        size_t req_bytes, bool cached, bool vpp_only = false) {
    const size_t sz = align_4k(req_bytes);
    if (sz == 0 || sz > 0x7FFFF000ull) return false;  // strictly < 2 GiB (safe for 32-bit bmlib/ioctl)
    const auto bytes = static_cast<unsigned int>(sz);
    // libsophon heap mask bit 1 selects VPP on CV84X6. No fallback to the
    // NPU heap: the QSA archive needs that headroom at 128K.
    const auto status = vpp_only ? bm_malloc_device_byte_heap_mask(dev, out, 1 << 1, bytes)
                                 : bm_malloc_device_byte(dev, out, bytes);
    if (status != BM_SUCCESS) return false;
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
    reg.push_back(MappedDevMem{*out, ptr, sz, cached});
    if (vaddr_out) *vaddr_out = ptr;
    return true;
  }

  bool alloc(bm_device_mem_t* out, size_t bytes) {
    return alloc_raw(owned_mems, out, bytes);
  }

  bool alloc_mapped(bm_device_mem_t* out, void** vaddr_out, size_t req_bytes, bool cached) {
    return alloc_mapped_raw(owned_mapped, out, vaddr_out, req_bytes, cached);
  }

  size_t linear_state_bytes() const {
    const size_t conv_b = size_t(kNumStages) * 2u * size_t(kLinearPerStage) * kConvDim * kConvK * 2u;
    const size_t rec_b = size_t(kNumLinear + (use_batched_prefill ? 1 : 0)) * kRecElems * 2u;
    const size_t ple_rows = size_t(kPleHistCols + 1);
    const size_t ple_b = 2u * ple_rows * kResDim * 2u;
    return conv_b + rec_b + ple_b;
  }

  size_t kv_bytes_per_token() const {
    return size_t(kNumStages) * 2u * kKvRowBytes;
  }

  size_t slot_base_ion_bytes() const {
    size_t sz = linear_state_bytes();
    sz += size_t(kNumStages) * 2u * align_4k(size_t(kv_dev_cap) * kKvRowBytes);
    if (use_cpu_rope || decode_prep_is_rope) {
      sz += size_t(kNumStages) * align_4k(size_t(max_stage_win) * kHidden * 2u);
    }
    if (!use_cpu_rope && decode_prep_is_rope) {
      sz += 2u * size_t(max_stage_win) * 4096u;
    }
    if (use_shift_stage) {
      sz += size_t(kNumStages) * align_4k(4u * kHidden * 2u);
    }
    return sz;
  }

  void free_slot_ion_kv_arrays(bool& active, int& g_cap, int& arch_len, int& dirty_rows, int& zeroed_end,
                               bm_device_mem_t hk[kNumStages], bm_device_mem_t hv[kNumStages],
                               bm_device_mem_t qk[kNumStages], void* qk_va[kNumStages], int& qk_cap) {
    for (int s = 0; s < kNumStages; ++s) {
      if (qk_va[s] && dev) {
        bm_mem_unmap_device_mem(dev, qk_va[s], static_cast<int>(align_4k(size_t(qk_cap) * 128u * 2u)));
        qk_va[s] = nullptr;
      }
      if (qk[s].size > 0 && dev) {
        bm_free_device(dev, qk[s]);
        qk[s] = bm_device_mem_t{};
      }
      if (hv[s].size > 0 && dev) {
        bm_free_device(dev, hv[s]);
        hv[s] = bm_device_mem_t{};
      }
      if (hk[s].size > 0 && dev) {
        bm_free_device(dev, hk[s]);
        hk[s] = bm_device_mem_t{};
      }
    }
    active = false;
    g_cap = 0;
    arch_len = 0;
    dirty_rows = 0;
    zeroed_end = 0;
    qk_cap = 0;
  }

  void free_active_ion_kv() {
    free_slot_ion_kv_arrays(ion_kv_active, ion_kv_groups_cap, ion_kv_archived_len, ion_kv_dirty_rows,
                            ion_kv_zeroed_end, ion_hk_arch, ion_hv_arch, ion_qsa_keys, ion_qsa_keys_vaddr,
                            ion_qsa_keys_cap);
    ion_qsa_keys_synced = 0;
  }

  void free_slot(SessionSlot& sl) {
    free_slot_ion_kv_arrays(sl.ion_kv_active, sl.ion_kv_groups_cap, sl.ion_kv_archived_len, sl.ion_kv_dirty_rows,
                            sl.ion_kv_zeroed_end, sl.ion_hk_arch, sl.ion_hv_arch, sl.ion_qsa_keys,
                            sl.ion_qsa_keys_vaddr, sl.ion_qsa_keys_cap);
    for (auto it = sl.slot_mapped.rbegin(); it != sl.slot_mapped.rend(); ++it) {
      if (it->vaddr && dev) {
        bm_mem_unmap_device_mem(dev, it->vaddr, static_cast<int>(it->map_size));
      }
      if (dev) {
        bm_free_device(dev, it->mem);
      }
    }
    sl.slot_mapped.clear();
    for (auto it = sl.slot_mems.rbegin(); it != sl.slot_mems.rend(); ++it) {
      if (dev) bm_free_device(dev, *it);
    }
    sl.slot_mems.clear();
  }

  bool alloc_slot(SessionSlot& sl) {
    bool ok = true;
    const size_t one_conv = size_t(kConvDim) * kConvK * 2u;
    const size_t ple_rows = size_t(kPleHistCols + 1);  // compact 10 rows (320 KiB/slot); L1 Prefill uses shared scratch
    for (int b = 0; b < 2; ++b) {
      for (int s = 0; s < kNumStages; ++s) {
        ok &= alloc_raw(sl.slot_mems, &sl.conv_stage_buf[b][s], size_t(kLinearPerStage) * one_conv);
        for (int j = 0; j < kLinearPerStage; ++j) {
          sl.conv_buf[b][s * kLinearPerStage + j] = view_mem(sl.conv_stage_buf[b][s], size_t(j) * one_conv, one_conv);
        }
      }
      ok &= alloc_raw(sl.slot_mems, &sl.ple_hist_buf[b], ple_rows * kResDim * 2u);
    }
    for (int i = 0; i < kNumLinear; ++i) {
      ok &= alloc_mapped_raw(sl.slot_mapped, &sl.rec_buf[i], &sl.rec_vaddr[i], kRecElems * 2u, /*cached=*/true);
    }
    if (use_batched_prefill) {
      ok &= alloc_mapped_raw(sl.slot_mapped, &sl.pf_rec_tmp, &sl.pf_rec_tmp_vaddr, kRecElems * 2u, /*cached=*/true);
    }
    for (int s = 0; s < kNumStages; ++s) {
      ok &= alloc_mapped_raw(sl.slot_mapped, &sl.hk_buf[s], &sl.hk_vaddr[s],
                             size_t(kv_dev_cap) * kKvRowBytes, /*cached=*/true);
      ok &= alloc_mapped_raw(sl.slot_mapped, &sl.hv_buf[s], &sl.hv_vaddr[s],
                             size_t(kv_dev_cap) * kKvRowBytes, /*cached=*/true);
      if (use_cpu_rope || decode_prep_is_rope) {
        ok &= alloc_mapped_raw(sl.slot_mapped, &sl.dev_mixed_hist[s], &sl.dev_mixed_hist_vaddr[s],
                               size_t(max_stage_win) * kHidden * 2u, /*cached=*/true);
      }
      if (use_shift_stage) {
        ok &= alloc_mapped_raw(sl.slot_mapped, &sl.qsa_tail_mixed_buf[s], &sl.qsa_tail_mixed_vaddr[s],
                               4u * kHidden * 2u, /*cached=*/true);
      }
      // Lazy-allocate Host-RAM qsa_group_to_slot only when Host incremental gather runs.
      std::fill(std::begin(sl.qsa_slot_group[s]), std::end(sl.qsa_slot_group[s]), -1);
    }
    if (!use_cpu_rope && decode_prep_is_rope) {
      ok &= alloc_raw(sl.slot_mems, &sl.dev_cos_hist, size_t(max_stage_win) * 4096u);
      ok &= alloc_raw(sl.slot_mems, &sl.dev_sin_hist, size_t(max_stage_win) * 4096u);
    }
    sl.ple_prev[0] = eos_id;
    sl.ple_prev[1] = eos_id;
    if (!ok) {
      free_slot(sl);
      return false;
    }
    return true;
  }

  bool zero_slot_device_state(SessionSlot& sl) {
    const size_t kv_dev_bytes = size_t(kv_dev_cap) * kKvRowBytes;
    std::vector<uint8_t> z(kRecElems * 2u, 0);
    for (int s = 0; s < kNumStages; ++s) {
      const size_t sb = size_t(kLinearPerStage) * kConvDim * kConvK * 2u;
      if (bm_memcpy_s2d_partial(dev, sl.conv_stage_buf[0][s], z.data(), static_cast<unsigned int>(sb)) != BM_SUCCESS) {
        return false;
      }
    }
    if (bm_memcpy_s2d_partial(dev, sl.ple_hist_buf[0], z.data(), kResDim * kPleHistCols * 2u) != BM_SUCCESS) {
      return false;
    }
    auto zero_mapped = [&](int lo, int hi) {
      for (int idx = lo; idx < hi; ++idx) {
        if (idx < kNumLinear) {
          std::memset(sl.rec_vaddr[idx], 0, kRecElems * 2u);
        } else {
          const int kvi = idx - kNumLinear;
          const int s = kvi / 2;
          if ((kvi & 1) == 0) {
            std::memset(sl.hk_vaddr[s], 0, kv_dev_bytes);
            if (sl.qsa_tail_mixed_vaddr[s]) std::memset(sl.qsa_tail_mixed_vaddr[s], 0, 4u * kHidden * 2u);
          } else {
            std::memset(sl.hv_vaddr[s], 0, kv_dev_bytes);
          }
        }
      }
    };
    const int total_bufs = kNumLinear + kNumStages * 2;
    if (pool4.started && pool4.num_threads > 1) {
      pool4.run_n(std::min(4, pool4.num_threads), [&](int tid, int nt) {
        zero_mapped((total_bufs * tid) / nt, (total_bufs * (tid + 1)) / nt);
      });
    } else {
      zero_mapped(0, total_bufs);
    }
    for (int i = 0; i < kNumLinear; ++i) {
      if (!flush_cached(sl.rec_buf[i], kRecElems * 2u)) return false;
    }
    for (int s = 0; s < kNumStages; ++s) {
      if (!flush_cached(sl.hk_buf[s], kv_dev_bytes)) return false;
      if (!flush_cached(sl.hv_buf[s], kv_dev_bytes)) return false;
      if (sl.qsa_tail_mixed_vaddr[s]) {
        if (!flush_cached(sl.qsa_tail_mixed_buf[s], 4u * kHidden * 2u)) return false;
      }
    }
    return true;
  }

  void swap_slot_with_active(SessionSlot& sl) {
    std::swap(length, sl.length);
    std::swap(position, sl.position);
    std::swap(conv_bank, sl.conv_bank);
    std::swap(ple_bank, sl.ple_bank);
    std::swap(ple_prev[0], sl.ple_prev[0]);
    std::swap(ple_prev[1], sl.ple_prev[1]);
    std::swap(session_trans, sl.session_trans);
    for (int b = 0; b < 2; ++b) {
      std::swap(ple_hist_buf[b], sl.ple_hist_buf[b]);
      for (int s = 0; s < kNumStages; ++s) std::swap(conv_stage_buf[b][s], sl.conv_stage_buf[b][s]);
      for (int i = 0; i < kNumLinear; ++i) std::swap(conv_buf[b][i], sl.conv_buf[b][i]);
    }
    for (int i = 0; i < kNumLinear; ++i) {
      std::swap(rec_buf[i], sl.rec_buf[i]);
      std::swap(rec_vaddr[i], sl.rec_vaddr[i]);
    }
    std::swap(pf_rec_tmp, sl.pf_rec_tmp);
    std::swap(pf_rec_tmp_vaddr, sl.pf_rec_tmp_vaddr);
    for (int s = 0; s < kNumStages; ++s) {
      std::swap(hk_buf[s], sl.hk_buf[s]);
      std::swap(hv_buf[s], sl.hv_buf[s]);
      std::swap(hk_vaddr[s], sl.hk_vaddr[s]);
      std::swap(hv_vaddr[s], sl.hv_vaddr[s]);
      std::swap(dev_mixed_hist[s], sl.dev_mixed_hist[s]);
      std::swap(dev_mixed_hist_vaddr[s], sl.dev_mixed_hist_vaddr[s]);
      std::swap(qsa_tail_mixed_buf[s], sl.qsa_tail_mixed_buf[s]);
      std::swap(qsa_tail_mixed_vaddr[s], sl.qsa_tail_mixed_vaddr[s]);
      std::swap(ion_hk_arch[s], sl.ion_hk_arch[s]);
      std::swap(ion_hv_arch[s], sl.ion_hv_arch[s]);
      std::swap(ion_qsa_keys[s], sl.ion_qsa_keys[s]);
      std::swap(ion_qsa_keys_vaddr[s], sl.ion_qsa_keys_vaddr[s]);
      std::swap(host_hk[s], sl.host_hk[s]);
      std::swap(host_hv[s], sl.host_hv[s]);
      mixed_hist[s].swap(sl.mixed_hist[s]);
      qsa_compressed[s].swap(sl.qsa_compressed[s]);
      qsa_compressed_bf16[s].swap(sl.qsa_compressed_bf16[s]);
      std::swap(qsa_slot_valid[s], sl.qsa_slot_valid[s]);
      for (int k = 0; k < kQsaTopGroups; ++k) std::swap(qsa_slot_group[s][k], sl.qsa_slot_group[s][k]);
      qsa_group_to_slot[s].swap(sl.qsa_group_to_slot[s]);
    }
    std::swap(dev_cos_hist, sl.dev_cos_hist);
    std::swap(dev_sin_hist, sl.dev_sin_hist);
    std::swap(qsa_tail_valid_start, sl.qsa_tail_valid_start);
    std::swap(qsa_tail_valid_rows, sl.qsa_tail_valid_rows);
    std::swap(ion_kv_active, sl.ion_kv_active);
    std::swap(ion_kv_groups_cap, sl.ion_kv_groups_cap);
    std::swap(ion_kv_archived_len, sl.ion_kv_archived_len);
    std::swap(ion_kv_dirty_rows, sl.ion_kv_dirty_rows);
    std::swap(ion_kv_zeroed_end, sl.ion_kv_zeroed_end);
    std::swap(ion_qsa_keys_cap, sl.ion_qsa_keys_cap);
    std::swap(ion_qsa_keys_synced, sl.ion_qsa_keys_synced);
    std::swap(host_kv_len, sl.host_kv_len);
    std::swap(hist_base, sl.hist_base);
    std::swap(host_hist_synced, sl.host_hist_synced);
    std::swap(qsa_groups_done, sl.qsa_groups_done);
    cos_hist.swap(sl.cos_hist);
    sin_hist.swap(sl.sin_hist);
    std::swap(qsa_slot_any_valid, sl.qsa_slot_any_valid);
    slot_mapped.swap(sl.slot_mapped);
    slot_mems.swap(sl.slot_mems);
  }

  int create_session() {
    if (failed) return -1;
    std::unique_ptr<SessionSlot> sl(new (std::nothrow) SessionSlot);
    if (!sl || !alloc_slot(*sl)) return -1;
    if (!zero_slot_device_state(*sl)) {
      free_slot(*sl);
      return -1;
    }
    const int sid = next_slot_id++;
    slots.emplace(sid, std::move(sl));
    return sid;
  }

  bool select_session(int slot_id) {
    if (failed) return false;
    if (slot_id == active_slot_id) return true;
    auto it_dst = slots.find(slot_id);
    if (it_dst == slots.end()) return false;
    invalidate_dec_mask_cache();
    wait_spec_idle();
    {
      std::lock_guard<std::mutex> mlk(spec_meta_mu);
      spec_last_num_cands = 0;
      spec_last_prev0 = -1;
      spec_last_prev1 = -1;
      spec_last_fetched.clear();
    }
    auto it_cur = slots.find(active_slot_id);
    if (it_cur != slots.end()) {
      swap_slot_with_active(*it_cur->second);
    }
    swap_slot_with_active(*it_dst->second);
    active_slot_id = slot_id;
    return true;
  }

  bool destroy_session(int slot_id) {
    if (slot_id <= 0) return false;  // slot 0 is the permanent default slot
    auto it = slots.find(slot_id);
    if (it == slots.end()) return false;
    if (slot_id == active_slot_id) {
      if (!select_session(0)) return false;
      it = slots.find(slot_id);
      if (it == slots.end()) return false;
    }
    free_slot(*it->second);
    slots.erase(it);
    return true;
  }

  int pick_qsa_kv_gather_stage(int g_arch, int N) const {
    for (size_t i = 0; i < qsa_kv_gather_configs.size(); ++i) {
      if (qsa_kv_gather_configs[i].first == g_arch && qsa_kv_gather_configs[i].second == N) {
        return static_cast<int>(i);
      }
    }
    return -1;
  }

  int pick_pf_exp_4x_stage(int M) const {
    for (size_t i = 0; i < pf_exp_4x_lens.size(); ++i) {
      if (pf_exp_4x_lens[i] == M) return static_cast<int>(i);
    }
    return -1;
  }

  int pick_pf_row_gather_stage(int rows) const {
    int best = -1;
    int best_r = INT_MAX;
    for (size_t i = 0; i < pf_row_gather_lens.size(); ++i) {
      const int r = pf_row_gather_lens[i];
      if (r >= rows && r < best_r) {
        best_r = r;
        best = static_cast<int>(i);
      }
    }
    return best;
  }

  // O6: Sync active slot's ION-resident QSA KV archive + BF16 keys + tail mixed rows back to Host RAM
  // (used on snapshot save, or graceful 32 GB fallback if ION allocation fails).
  bool sync_ion_kv_to_host() {
    if (!ion_kv_active) return true;
    const int n_rows = ion_kv_archived_len;
    if (n_rows > 0) {
      const size_t kv_bytes = size_t(n_rows) * kKvRowBytes;
      std::vector<uint8_t> tmp(kv_bytes);
      for (int s = 0; s < kNumStages; ++s) {
        host_hk[s].resize_rows(size_t(n_rows));
        host_hv[s].resize_rows(size_t(n_rows));
        if (bm_memcpy_d2s_partial(dev, tmp.data(), view_mem(ion_hk_arch[s], 0, kv_bytes),
                                  static_cast<unsigned int>(kv_bytes)) != BM_SUCCESS) {
          return false;
        }
        host_hk[s].write_rows(0, tmp.data(), size_t(n_rows));
        if (bm_memcpy_d2s_partial(dev, tmp.data(), view_mem(ion_hv_arch[s], 0, kv_bytes),
                                  static_cast<unsigned int>(kv_bytes)) != BM_SUCCESS) {
          return false;
        }
        host_hv[s].write_rows(0, tmp.data(), size_t(n_rows));
      }
      host_kv_len = n_rows;
    }
    if (qsa_groups_done > 0 && ion_qsa_keys_cap >= qsa_groups_done) {
      const size_t kb = size_t(qsa_groups_done) * 128u * 2u;
      for (int s = 0; s < kNumStages; ++s) {
        ensure_qsa_compressed_rows(s, size_t(qsa_groups_done));
        if (bm_mem_invalidate_partial_device_mem(dev, &ion_qsa_keys[s], 0,
                                                 static_cast<unsigned int>(kb)) != BM_SUCCESS) {
          return false;
        }
        const uint16_t* src = static_cast<const uint16_t*>(ion_qsa_keys_vaddr[s]);
        std::memcpy(qsa_compressed_bf16[s].data(), src, kb);
        float* dst_f = qsa_compressed[s].data();
        const size_t n = size_t(qsa_groups_done) * 128u;
        for (size_t i = 0; i < n; ++i) dst_f[i] = bf16_to_f32(src[i]);
      }
    }
    if (qsa_tail_valid_rows > 0 && qsa_tail_valid_start == hist_base) {
      const size_t tb = size_t(qsa_tail_valid_rows) * kHidden * 2u;
      for (int s = 0; s < kNumStages; ++s) {
        mixed_hist[s].resize(size_t(qsa_tail_valid_rows) * kHidden);
        if (!read_cached(qsa_tail_mixed_buf[s], qsa_tail_mixed_vaddr[s], mixed_hist[s].data(), tb)) {
          return false;
        }
      }
      host_hist_synced = hist_base + qsa_tail_valid_rows;
    }
    return true;
  }

  // Compute the ion_qsa_keys group capacity required so that ANY qwen4_qsa_score
  // stage selected for any valid g_hist <= target_g and any mq in {1,4,16,64,256}
  // satisfies g_pad <= target_qk_g (avoids g_pad > ion_qsa_keys_cap when mq in
  // {4,16,64} lacks intermediate G_pad buckets such as 2048, 8192, 16384).
  int ion_qsa_keys_cap_for_arch(int target_g) const {
    int qk_g = target_g;
    if (!qsa_score_configs.empty()) {
      static constexpr int kAllMqs[5] = {1, 4, 16, 64, 256};
      for (int mq : kAllMqs) {
        const int st = pick_qsa_score_stage(mq, target_g);
        if (st >= 0) {
          qk_g = std::max(qk_g, qsa_score_configs[size_t(st)].second);
        }
      }
    }
    return qk_g;
  }

  // Zero [off_b .. off_b + len_b) across all stages' ION KV archive buffers using
  // hardware bm_memset_device_ext, syncing every 4 stages (<= 8 async ops in flight)
  // to stay within CV84X6's 16-slot hardware command FIFO and ensure visibility before gather.
  bool zero_ion_kv_range(bm_device_mem_t hk[kNumStages], bm_device_mem_t hv[kNumStages],
                         size_t off_b, size_t len_b, bool latch_fault = true) {
    if (len_b == 0) return true;
    int z = 0;
    for (int s = 0; s < kNumStages; ++s) {
      if (bm_memset_device_ext(dev, &z, 1, view_mem(hk[s], off_b, len_b)) != BM_SUCCESS ||
          bm_memset_device_ext(dev, &z, 1, view_mem(hv[s], off_b, len_b)) != BM_SUCCESS) {
        if (latch_fault) {
          hw_fault = true;
          failed = true;
        }
        return false;
      }
      if (((s & 3) == 3) || (s + 1 == kNumStages)) {
        if (plan_.sync(dev) != BM_SUCCESS) {
          hw_fault = true;
          failed = true;
          return false;
        }
      }
    }
    return true;
  }

  static constexpr int kIonKvZeroAheadRows = 256;
  static constexpr int kIonKvDecodeHeadroom = 256;

  // Guarantee every unpopulated row in [valid_rows_start .. align_up_4(need_rows_end)) of
  // ion_hk_arch / ion_hv_arch is zeroed (in 256-row ~5 MiB windows = ~0.25 ms once per 256
  // tokens instead of zeroing 640-1280 MiB upfront on power-of-2 capacity growth).
  bool ensure_ion_kv_zeroed_upto(int need_rows_end, int valid_rows_start, bool latch_fault = true) {
    if (!ion_kv_active || ion_kv_groups_cap <= 0) return true;
    const int cap_rows = ion_kv_groups_cap * kQsaGroup;
    const int req = std::min(cap_rows, ((std::max(0, need_rows_end) + kQsaGroup - 1) / kQsaGroup) * kQsaGroup);
    if (ion_kv_zeroed_end >= req) return true;
    const int start = std::min(cap_rows, std::max(ion_kv_zeroed_end, std::max(0, valid_rows_start)));
    const int target = std::min(cap_rows, std::max(req, start + kIonKvZeroAheadRows));
    if (target > start) {
      if (!zero_ion_kv_range(ion_hk_arch, ion_hv_arch,
                             size_t(start) * kKvRowBytes,
                             size_t(target - start) * kKvRowBytes,
                             latch_fault)) {
        return false;
      }
    }
    ion_kv_zeroed_end = std::max(ion_kv_zeroed_end, target);
    return true;
  }

  // O6: Lazy ION-resident 128K QSA KV archive allocator (8K->16K->32K->64K->128K, each alloc <= 128 MiB).
  // Zero-initializes a small sliding lookahead window (256 rows) on alloc/growth and before any partial
  // 4-row QSA block gather so recycled ION pages can never inject NaN without a 100-200 ms tail-zero spike.
  bool ensure_ion_kv_capacity(int need_rows) {
    if (!ion_kv_default_enabled || !qsa_kv_gather_net || qsa_kv_gather_arch_groups.empty()) return false;
    const int need_g = std::max(1, (need_rows + kQsaGroup - 1) / kQsaGroup);
    int target_g = -1;
    for (int g : qsa_kv_gather_arch_groups) {
      if (g >= need_g) {
        target_g = g;
        break;
      }
    }
    if (target_g < 0) return false;
    const int target_qk_g = ion_qsa_keys_cap_for_arch(target_g);
    if (ion_kv_active && ion_kv_groups_cap >= target_g && ion_qsa_keys_cap >= target_qk_g) return true;

    const size_t kv_alloc_bytes = size_t(target_g) * kQsaGroup * kKvRowBytes;
    const size_t qk_alloc_bytes = align_4k(size_t(target_qk_g) * 128u * 2u);
    bm_device_mem_t new_hk[kNumStages]{};
    bm_device_mem_t new_hv[kNumStages]{};
    bm_device_mem_t new_qk[kNumStages]{};
    void* new_qk_va[kNumStages]{};
    auto cleanup_new = [&]() {
      for (int s = 0; s < kNumStages; ++s) {
        if (new_qk_va[s]) bm_mem_unmap_device_mem(dev, new_qk_va[s], static_cast<int>(qk_alloc_bytes));
        if (new_qk[s].size > 0) bm_free_device(dev, new_qk[s]);
        if (new_hv[s].size > 0) bm_free_device(dev, new_hv[s]);
        if (new_hk[s].size > 0) bm_free_device(dev, new_hk[s]);
      }
    };
    bool ok = true;
    for (int s = 0; ok && s < kNumStages; ++s) {
      if (bm_malloc_device_byte(dev, &new_hk[s], static_cast<unsigned int>(kv_alloc_bytes)) != BM_SUCCESS ||
          bm_malloc_device_byte(dev, &new_hv[s], static_cast<unsigned int>(kv_alloc_bytes)) != BM_SUCCESS ||
          bm_malloc_device_byte(dev, &new_qk[s], static_cast<unsigned int>(qk_alloc_bytes)) != BM_SUCCESS) {
        ok = false;
        break;
      }
      unsigned long long va = 0;
      if (bm_mem_mmap_device_mem(dev, &new_qk[s], &va) != BM_SUCCESS || va == 0) {
        ok = false;
        break;
      }
      new_qk_va[s] = reinterpret_cast<void*>(va);
      std::memset(new_qk_va[s], 0, qk_alloc_bytes);
      if (bm_mem_flush_partial_device_mem(dev, &new_qk[s], 0, static_cast<unsigned int>(qk_alloc_bytes)) != BM_SUCCESS) {
        ok = false;
        break;
      }
    }
    if (!ok) {
      cleanup_new();
      return false;
    }

    const int old_rows = ion_kv_active ? ion_kv_archived_len : 0;
    const size_t old_kv_b = size_t(old_rows) * kKvRowBytes;
    // Preserve existing archived KV & compressed keys on lazy capacity growth (e.g. 8K -> 16K -> 32K),
    // syncing every 4 stages (<= 12 async D2D ops in flight) to stay within the 16-slot hardware FIFO.
    if (ion_kv_active) {
      const size_t old_qk_b = size_t(std::min(qsa_groups_done, ion_qsa_keys_cap)) * 128u * 2u;
      for (int s = 0; s < kNumStages; ++s) {
        if (old_kv_b > 0) {
          if (bm_memcpy_d2d_byte(dev, new_hk[s], 0, ion_hk_arch[s], 0, old_kv_b) != BM_SUCCESS ||
              bm_memcpy_d2d_byte(dev, new_hv[s], 0, ion_hv_arch[s], 0, old_kv_b) != BM_SUCCESS) {
            ok = false;
            break;
          }
        }
        if (old_qk_b > 0) {
          if (bm_memcpy_d2d_byte(dev, new_qk[s], 0, ion_qsa_keys[s], 0, old_qk_b) != BM_SUCCESS) {
            ok = false;
            break;
          }
        }
        if ((old_kv_b > 0 || old_qk_b > 0) && (((s & 3) == 3) || (s + 1 == kNumStages))) {
          if (plan_.sync(dev) != BM_SUCCESS) {
            hw_fault = true;
            failed = true;
            ok = false;
            break;
          }
        }
      }
      if (!ok) {
        cleanup_new();
        return false;
      }
    }
    // Zero only the immediate 256-row sliding lookahead past old_rows (<= 5 MiB, ~0.25 ms);
    // subsequent prefill/decode calls advance ion_kv_zeroed_end via ensure_ion_kv_zeroed_upto().
    const int cap_rows = target_g * kQsaGroup;
    const int aligned_old = ((old_rows + kQsaGroup - 1) / kQsaGroup) * kQsaGroup;
    const int init_zero_end = std::min(cap_rows, aligned_old + kIonKvZeroAheadRows);
    if (init_zero_end > old_rows) {
      if (!zero_ion_kv_range(new_hk, new_hv, old_kv_b,
                             size_t(init_zero_end - old_rows) * kKvRowBytes, /*latch_fault=*/false)) {
        cleanup_new();
        return false;
      }
    }
    int keep_arch = 0;
    int keep_qk_synced = 0;
    if (ion_kv_active) {
      keep_arch = ion_kv_archived_len;
      keep_qk_synced = ion_qsa_keys_synced;
      free_active_ion_kv();
      ion_kv_archived_len = keep_arch;
      ion_qsa_keys_synced = keep_qk_synced;
    }
    for (int s = 0; s < kNumStages; ++s) {
      ion_hk_arch[s] = new_hk[s];
      ion_hv_arch[s] = new_hv[s];
      ion_qsa_keys[s] = new_qk[s];
      ion_qsa_keys_vaddr[s] = new_qk_va[s];
    }
    ion_kv_groups_cap = target_g;
    ion_qsa_keys_cap = target_qk_g;
    ion_kv_dirty_rows = keep_arch;
    ion_kv_zeroed_end = init_zero_end;
    ion_kv_active = true;
    return true;
  }

  // Try allocating with decode headroom first so power-of-2 prompts (16K/32K/64K) do not
  // trigger an ION doubling + D2D archive copy on Decode Step 0; fall back cleanly to exact
  // need_rows on OOM before ever dropping back to Host-RAM KV.
  bool ensure_ion_kv_capacity_with_headroom(int exact_rows, int headroom_rows = kIonKvDecodeHeadroom) {
    const int max_rows = qsa_kv_gather_arch_groups.empty() ? capacity
                                                           : std::min(capacity, qsa_kv_gather_arch_groups.back() * kQsaGroup);
    if (headroom_rows > 0) {
      const int with_hr = std::min(max_rows, exact_rows + headroom_rows);
      if (with_hr > exact_rows && ensure_ion_kv_capacity(with_hr)) {
        return true;
      }
    }
    if (ensure_ion_kv_capacity(exact_rows)) return true;
    if (ion_kv_active) {
      sync_ion_kv_to_host();
      free_active_ion_kv();
    }
    return false;
  }

  bool upload_qsa_keys_to_ion(int g_start, int n_groups) {
    if (!ion_kv_active || n_groups <= 0) return true;
    if (g_start + n_groups > ion_qsa_keys_cap) return false;
    const size_t off_b = size_t(g_start) * 128u * 2u;
    const size_t len_b = size_t(n_groups) * 128u * 2u;
    for (int s = 0; s < kNumStages; ++s) {
      if (qsa_compressed_bf16[s].size() < size_t(g_start + n_groups) * 128u) {
        sync_qsa_compressed_bf16(s, size_t(g_start), size_t(n_groups));
      }
      std::memcpy(static_cast<uint8_t*>(ion_qsa_keys_vaddr[s]) + off_b,
                  qsa_compressed_bf16[s].data() + size_t(g_start) * 128u, len_b);
      if (!flush_cached(ion_qsa_keys[s], len_b, off_b)) return false;
    }
    return true;
  }

  bool ensure_ion_qsa_keys_synced() {
    if (!ion_kv_active) return true;
    if (ion_qsa_keys_synced < qsa_groups_done) {
      if (!upload_qsa_keys_to_ion(ion_qsa_keys_synced, qsa_groups_done - ion_qsa_keys_synced)) {
        return false;
      }
      ion_qsa_keys_synced = qsa_groups_done;
    }
    return true;
  }

  bool ensure_qsa_tail_mixed_ready(int grp_start, int grp_row) {
    if (grp_row < 0 || grp_row >= kQsaGroup) return false;
    if (qsa_tail_valid_start == grp_start && qsa_tail_valid_rows >= grp_row) return true;
    const size_t full_b = 4u * kHidden * 2u;
    if (grp_row == 0) {
      if (qsa_group_q1_stage >= 0) {
        // Stage 2 (N=1) reads only row grp_row on steps 0..2; by step 3 all 4 rows are written by TPU.
        qsa_tail_valid_start = grp_start;
        qsa_tail_valid_rows = 0;
        return true;
      }
      for (int s = 0; s < kNumStages; ++s) {
        std::memset(qsa_tail_mixed_vaddr[s], 0, full_b);
        if (!flush_cached(qsa_tail_mixed_buf[s], full_b)) return false;
      }
      qsa_tail_valid_start = grp_start;
      qsa_tail_valid_rows = 0;
      return true;
    }
    const int local_start = grp_start - hist_base;
    if (local_start < 0) return false;
    const size_t copy_b = size_t(grp_row) * kHidden * 2u;
    for (int s = 0; s < kNumStages; ++s) {
      if (size_t(local_start + grp_row) * kHidden > mixed_hist[s].size()) return false;
      uint8_t* dst = static_cast<uint8_t*>(qsa_tail_mixed_vaddr[s]);
      std::memcpy(dst, mixed_hist[s].data() + size_t(local_start) * kHidden, copy_b);
      if (full_b > copy_b) std::memset(dst + copy_b, 0, full_b - copy_b);
      if (!flush_cached(qsa_tail_mixed_buf[s], full_b)) return false;
    }
    qsa_tail_valid_start = grp_start;
    qsa_tail_valid_rows = grp_row;
    return true;
  }

  // Archive [ion_kv_archived_len .. length) KV into ION-resident 128K archive (fast D2D from hk_buf or S2D from host_hk).
  bool ensure_ion_kv_archived(int extra_headroom_rows = 1, int decode_headroom_rows = kIonKvDecodeHeadroom) {
    if (!ensure_ion_kv_capacity_with_headroom(length + std::max(0, extra_headroom_rows), decode_headroom_rows)) {
      return false;
    }
    if (ion_kv_archived_len < length) {
      const size_t start_r = size_t(ion_kv_archived_len);
      const size_t add_r = size_t(length - ion_kv_archived_len);
      const size_t off_b = start_r * kKvRowBytes;
      const size_t add_b = add_r * kKvRowBytes;
      if (host_kv_len >= length) {
        std::vector<uint8_t> tmp(add_b);
        for (int s = 0; s < kNumStages; ++s) {
          host_hk[s].copy_rows_to(start_r, tmp.data(), add_r);
          if (bm_memcpy_s2d_partial(dev, view_mem(ion_hk_arch[s], off_b, add_b), tmp.data(),
                                    static_cast<unsigned int>(add_b)) != BM_SUCCESS) {
            return false;
          }
          host_hv[s].copy_rows_to(start_r, tmp.data(), add_r);
          if (bm_memcpy_s2d_partial(dev, view_mem(ion_hv_arch[s], off_b, add_b), tmp.data(),
                                    static_cast<unsigned int>(add_b)) != BM_SUCCESS) {
            return false;
          }
        }
      } else {
        if (length > max_stage_win) return false;
        for (int s = 0; s < kNumStages; ++s) {
          if (bm_memcpy_d2d_byte(dev, ion_hk_arch[s], off_b, hk_buf[s], off_b, add_b) != BM_SUCCESS ||
              bm_memcpy_d2d_byte(dev, ion_hv_arch[s], off_b, hv_buf[s], off_b, add_b) != BM_SUCCESS) {
            hw_fault = true;
            failed = true;
            return false;
          }
          if (((s & 3) == 3) || (s + 1 == kNumStages)) {
            if (plan_.sync(dev) != BM_SUCCESS) {
              hw_fault = true;
              failed = true;
              return false;
            }
          }
        }
      }
      ion_kv_archived_len = length;
      ion_kv_dirty_rows = std::max(ion_kv_dirty_rows, length);
    }
    return true;
  }

  // O7: Pre-interleave expert W4BF16 scales (0x4100, scale) once per layer at open.
  // 64 GB board: resident in ION (40 x 24 MiB = 960 MiB); 32 GB fallback: Host RAM + 24 MiB ION scratch.
  bool init_packed_expert_scales() {
    if (!use_expert_mlp_moe || !exp_mlp_packed_scales) return true;
    return pack_scales("CV_Q4F_PACKED_SCALES", pool4, owned_mems,
                       [this](auto* mem, void** ptr, size_t bytes, bool cached) {
                         return alloc_mapped(mem, ptr, bytes, cached);
                       });
  }


  struct FgBusyGuard {
    FastEngine* e;
    explicit FgBusyGuard(FastEngine* eng) : e(eng) {
      e->fg_busy_count.fetch_add(1, std::memory_order_acq_rel);
      e->last_fg_activity_us.store(static_cast<int64_t>(now_us()), std::memory_order_release);
    }
    ~FgBusyGuard() {
      e->last_fg_activity_us.store(static_cast<int64_t>(now_us()), std::memory_order_release);
      e->fg_busy_count.fetch_sub(1, std::memory_order_acq_rel);
    }
  };

  void start_spec_worker() {
    if (spec_thread.joinable()) return;
    spec_stop = false;
    spec_epoch = 0;
    spec_busy.store(false, std::memory_order_relaxed);
    spec_cancel.store(false, std::memory_order_relaxed);
    spec_thread = std::thread(&FastEngine::spec_worker_loop, this);
  }

  void wait_spec_idle() {
    spec_cancel.store(true, std::memory_order_release);
    if (!spec_thread.joinable()) return;
    std::unique_lock<std::mutex> lk(spec_mu);
    spec_cv.wait(lk, [&]() { return !spec_busy.load(std::memory_order_acquire); });
  }

  void stop_background_workers() {
    // 1) Stop background sequential warmup thread
    warmup_stop.store(true, std::memory_order_release);
    warmup_cv.notify_all();
    if (warmup_thread.joinable()) warmup_thread.join();

    // 2) Stop decode speculative prefetch worker thread
    spec_cancel.store(true, std::memory_order_release);
    if (spec_thread.joinable()) {
      {
        std::lock_guard<std::mutex> lk(spec_mu);
        spec_stop = true;
        ++spec_epoch;
      }
      spec_cv.notify_all();
      spec_thread.join();
    }
    spec_busy.store(false, std::memory_order_relaxed);

    // 3) Stop MoE launch worker and FastPool before unmapping ION / destroying BMRuntime
    moe_launcher.shutdown();
    pool4.shutdown();
  }

  bool wait_warmup(int timeout_ms) {
    if (!warmup_thread.joinable()) return warmup_done.load(std::memory_order_acquire);
    std::unique_lock<std::mutex> lk(warmup_mu);
    if (timeout_ms < 0) {
      warmup_cv.wait(lk, [&]() { return warmup_done.load(std::memory_order_acquire); });
      return true;
    }
    return warmup_cv.wait_for(lk, std::chrono::milliseconds(timeout_ms),
                              [&]() { return warmup_done.load(std::memory_order_acquire); });
  }

  // Host PLE is an immutable file mapping. An optional sequential reader
  // warms the same inode while random foreground misses fault only one page.
  // On success the reader owns fd. It never touches the mapping or the TPU.
  bool start_host_ple_warmup(int fd, uint64_t bytes) {
    static constexpr size_t chunk = 256u << 10;
    std::unique_ptr<uint8_t[]> scratch(new (std::nothrow) uint8_t[chunk]);
    if (!scratch) return false;
    try {
      warmup_thread = std::thread([this, fd, bytes, buf = std::move(scratch)] {
        uint64_t off = 0;
        while (off < bytes && !warmup_stop.load(std::memory_order_acquire)) {
          const size_t n = std::min<uint64_t>(bytes - off, chunk);
          if (!pread_all(fd, buf.get(), n, off)) {
            std::fprintf(stderr, "[q4f] host PLE warmup stopped at %llu bytes\n",
                         static_cast<unsigned long long>(off));
            break;
          }
          off += n;
        }
        ::close(fd);
        if (off > ple_hdr.data_offset) {
          warmup_loaded_rows.store((off - ple_hdr.data_offset) / ple_hdr.row_stride,
                                   std::memory_order_release);
        }
        {
          std::lock_guard<std::mutex> lk(warmup_mu);
          warmup_done.store(true, std::memory_order_release);
        }
        warmup_cv.notify_all();
      });
    } catch (const std::system_error&) {
      return false;
    }
    return true;
  }

  void start_warmup_thread_if_present() {
    if (warmup_thread.joinable()) return;  // Host reader already started at mmap.
    if (ple_mem_mode != PleMemMode::EmmcDirect || !ple_row_cache.enabled() || hot_cache_path.empty()) {
      warmup_done.store(true, std::memory_order_release);
      return;
    }
    struct stat st{};
    if (::stat(hot_cache_path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) {
      warmup_done.store(true, std::memory_order_release);
      return;
    }
    warmup_stop.store(false, std::memory_order_release);
    warmup_done.store(false, std::memory_order_release);
    warmup_loaded_rows.store(0, std::memory_order_relaxed);
    warmup_thread = std::thread([this]() {
      const double t0 = now_us();
      uint64_t loaded = 0;
      auto should_stop = [this]() -> bool {
        return warmup_stop.load(std::memory_order_acquire);
      };
      auto yield_if_busy = [this]() {
        // Yield the cmdq_en=0 eMMC bus whenever foreground inference is active or recently active (<50 ms)
        while (!warmup_stop.load(std::memory_order_acquire)) {
          const int busy = fg_busy_count.load(std::memory_order_acquire);
          const int64_t last_us = last_fg_activity_us.load(std::memory_order_acquire);
          const int64_t cur_us = static_cast<int64_t>(now_us());
          if (busy == 0 && (last_us == 0 || (cur_us - last_us) >= 50000)) {
            break;
          }
          std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
      };
      bool ok = ple_row_cache.load_hot_snapshot_chunked(
          hot_cache_path, ple_hdr, ple_bytes_loaded, should_stop, yield_if_busy, &loaded);
      warmup_loaded_rows.store(loaded, std::memory_order_release);
      if (ok && loaded > 0) {
        std::fprintf(stderr, "[q4f] background hot-cache warmup loaded %llu rows in %.1f ms\n",
                     static_cast<unsigned long long>(loaded), (now_us() - t0) / 1000.0);
      } else if (!ok) {
        std::fprintf(stderr, "[q4f] hot-cache snapshot rejected/corrupt: %s\n", hot_cache_path.c_str());
      }
      {
        std::lock_guard<std::mutex> lk(warmup_mu);
        warmup_done.store(true, std::memory_order_release);
      }
      warmup_cv.notify_all();
    });
  }

  void predict_next_candidates(int32_t prev0, int32_t prev1, int32_t* out_cands, int* out_n) const {
    int n = 0;
    const int k = std::max(1, std::min(12, spec_topk));
    auto add_cand = [&](int32_t c) {
      if (c < 0 || c >= kVocab || n >= k) return;
      for (int i = 0; i < n; ++i) {
        if (out_cands[i] == c) return;
      }
      out_cands[n++] = c;
    };
    int32_t tmp[12];
    // 1) Online session bigram suffix (highest precision for domain/prompt/code patterns)
    size_t got = session_trans.lookup_bigram(prev0, prev1, tmp, 4);
    for (size_t i = 0; i < got; ++i) add_cand(tmp[i]);
    // 2) Offline static bigram transition table
    if (n < k && ple_trans_table.is_open()) {
      got = ple_trans_table.lookup_bigram(prev0, prev1, tmp, 4);
      for (size_t i = 0; i < got; ++i) add_cand(tmp[i]);
    }
    // 3) Online session unigram suffix
    if (n < k) {
      got = session_trans.lookup_unigram(prev1, tmp, 4);
      for (size_t i = 0; i < got; ++i) add_cand(tmp[i]);
    }
    // 4) Offline static unigram transition table
    if (n < k && ple_trans_table.is_open()) {
      got = ple_trans_table.lookup_unigram(prev1, tmp, static_cast<size_t>(k));
      for (size_t i = 0; i < got; ++i) add_cand(tmp[i]);
    }
    *out_n = n;
  }

  void kick_speculative_prefetch(int32_t prev0, int32_t prev1) {
    if (!spec_prefetch_enabled || ple_mem_mode != PleMemMode::EmmcDirect || !ple_row_cache.enabled()) return;
    if (!spec_thread.joinable()) return;
    // Prediction accuracy belongs to the next token even if the previous
    // read is still in flight. Never queue a second job behind that read.
    double cur_row_ms;
    int32_t cands[12]{};
    int nc = 0;
    predict_next_candidates(prev0, prev1, cands, &nc);
    {
      std::lock_guard<std::mutex> mlk(spec_meta_mu);
      spec_last_prev0 = prev0;
      spec_last_prev1 = prev1;
      spec_last_num_cands = nc;
      for (int i = 0; i < nc; ++i) spec_last_cands[i] = cands[i];
      spec_last_fetched.clear();
      spec_track_fetches = !spec_busy.load(std::memory_order_acquire);
      if (!spec_track_fetches) return;
      cur_row_ms = ema_row_us / 1000.0;
    }

    // Adaptive deadline tightening under high eMMC latency (e.g., 20 MB/s background write jitter)
    const double base_budget_ms = std::max(0.0, std::min(20.0, spec_budget_ms));
    // Reserve ~16 * cur_row_ms safety margin when storage slows down; skip completely if > 1.2 ms/row
    double eff_budget_ms = base_budget_ms;
    if (cur_row_ms > 1.2) {
      eff_budget_ms = 0.0;
    } else if (cur_row_ms > 0.35) {
      eff_budget_ms = std::max(0.0, base_budget_ms - (cur_row_ms - 0.35) * 14.0);
    }

    if (nc == 0 || eff_budget_ms < 1.0) {
      if (nc > 0 && eff_budget_ms < 1.0) {
        spec_budget_cutoffs_atomic.fetch_add(1, std::memory_order_relaxed);
      }
      return;
    }

    spec_cancel.store(false, std::memory_order_release);
    {
      std::lock_guard<std::mutex> lk(spec_mu);
      spec_job_prev0 = prev0;
      spec_job_prev1 = prev1;
      spec_job_num_cands = nc;
      for (int i = 0; i < nc; ++i) spec_job_cands[i] = cands[i];
      spec_job_start_us = now_us();
      spec_job_budget_us = eff_budget_ms * 1000.0;
      spec_busy.store(true, std::memory_order_release);
      ++spec_epoch;
    }
    spec_cv.notify_one();
  }

  void spec_worker_loop() {
    uint64_t seen = 0;
    std::vector<uint32_t> miss_rows;
    miss_rows.reserve(192);
    uint8_t batch_buf[8 * kPleBf16RowStride];
    while (true) {
      int32_t prev0 = 0, prev1 = 0;
      int32_t cands[12]{};
      int nc = 0;
      double t_start = 0.0;
      double budget_us = 0.0;
      {
        std::unique_lock<std::mutex> lk(spec_mu);
        spec_cv.wait(lk, [&]() { return spec_epoch != seen; });
        seen = spec_epoch;
        if (spec_stop) return;
        prev0 = spec_job_prev0;
        prev1 = spec_job_prev1;
        nc = spec_job_num_cands;
        for (int i = 0; i < nc; ++i) cands[i] = spec_job_cands[i];
        t_start = spec_job_start_us;
        budget_us = spec_job_budget_us;
      }

      // Collect unique missing global_rows across Top-K candidates (Bigram heads first per candidate!)
      miss_rows.clear();
      const uint32_t nh = ple_hdr.num_heads;
      const uint32_t half = nh / 2u;
      for (int ci = 0; ci < nc; ++ci) {
        if (spec_cancel.load(std::memory_order_acquire) || (now_us() - t_start) >= budget_us) {
          spec_budget_cutoffs_atomic.fetch_add(1, std::memory_order_relaxed);
          break;
        }
        uint32_t rows[kPleMaxHeads];
        ple_hash_window(ple_hdr, cands[ci], prev1, prev0, rows);
        auto consider = [&](uint32_t h) {
          const uint32_t grow = static_cast<uint32_t>(ple_hdr.head_offsets[h] + rows[h]);
          if (ple_row_cache.contains(grow)) return;
          for (uint32_t prev_g : miss_rows) {
            if (prev_g == grow) return;
          }
          miss_rows.push_back(grow);
        };
        for (uint32_t h = 0; h < half; ++h) consider(h);
        for (uint32_t h = half; h < nh; ++h) consider(h);
      }

      // Issue small 4-row batches with strict time-window cutoff before every batch
      constexpr size_t kSubBatch = 4u;
      for (size_t off = 0; off < miss_rows.size(); off += kSubBatch) {
        if (spec_cancel.load(std::memory_order_acquire)) break;
        const double elapsed = now_us() - t_start;
        if (elapsed >= budget_us) {
          spec_budget_cutoffs_atomic.fetch_add(1, std::memory_order_relaxed);
          break;
        }
        const size_t cnt = std::min(kSubBatch, miss_rows.size() - off);
        uint32_t sub[kSubBatch];
        for (size_t i = 0; i < cnt; ++i) sub[i] = miss_rows[off + i];
        std::sort(sub, sub + cnt);
        uint64_t calls = 0, bytes = 0;
        const double tr0 = now_us();
        if (bg_ple_io.read_batch(sub, batch_buf, cnt, &calls, &bytes)) {
          const double dt_row = (now_us() - tr0) / static_cast<double>(cnt);
          spec_bg_calls_atomic.fetch_add(calls, std::memory_order_relaxed);
          spec_bg_bytes_atomic.fetch_add(bytes, std::memory_order_relaxed);
          spec_prefetch_rows_atomic.fetch_add(cnt, std::memory_order_relaxed);
          for (size_t i = 0; i < cnt; ++i) {
            // Insert with mark_ref=false so unhit speculative rows evict before real hot rows!
            ple_row_cache.insert(sub[i], batch_buf + i * ple_hdr.row_stride, /*mark_ref=*/false);
          }
          std::lock_guard<std::mutex> mlk(spec_meta_mu);
          ema_row_us = ema_row_us * 0.85 + dt_row * 0.15;
          if (spec_track_fetches)
            spec_last_fetched.insert(spec_last_fetched.end(), sub, sub + cnt);
        }
      }

      {
        std::lock_guard<std::mutex> lk(spec_mu);
        spec_busy.store(false, std::memory_order_release);
      }
      spec_cv.notify_all();
    }
  }

  bool load_ple(const std::string& path, const std::string& base_dir, PleMemMode mode) {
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
    if (!pread_all(fd, &ple_hdr, sizeof(ple_hdr), 0) || !validate_ple_header(ple_hdr, fbytes) ||
        (ple_hdr.magic == cv84x6::q4cpu::kPleBf16Magic &&
         (ple_hdr.vocab_size != kVocab || ple_hdr.eos_id >= ple_hdr.vocab_size))) {
      std::fprintf(stderr, "[q4f] invalid PLE header or size (%llu B): %s\n",
                   static_cast<unsigned long long>(fbytes), path.c_str());
      ::close(fd);
      return false;
    }
    if (mode == PleMemMode::Host) {
      const char* async = std::getenv("CV_Q4F_PLE_ASYNC_WARMUP");
      const bool lazy = async && std::strcmp(async, "1") == 0;
      const int flags = lazy ? MAP_SHARED : MAP_SHARED | MAP_POPULATE;
      void* p = ::mmap(nullptr, static_cast<size_t>(fbytes), PROT_READ, flags, fd, 0);
      if (p == MAP_FAILED) {
        p = ::mmap(nullptr, static_cast<size_t>(fbytes), PROT_READ, MAP_SHARED, fd, 0);
        if (p == MAP_FAILED) {
          std::fprintf(stderr, "[q4f] mmap failed for %s (%llu B)\n", path.c_str(),
                       static_cast<unsigned long long>(fbytes));
          ::close(fd);
          return false;
        }
        ::madvise(p, static_cast<size_t>(fbytes), MADV_WILLNEED);
      }
      if (lazy) ::madvise(p, static_cast<size_t>(fbytes), MADV_RANDOM);
      if (!lazy || !start_host_ple_warmup(fd, fbytes)) {
        if (lazy) ::madvise(p, static_cast<size_t>(fbytes), MADV_WILLNEED);
        ::close(fd);
      }
      ple_host_mmap = p;
      ple_host_mmap_size = static_cast<size_t>(fbytes);
      const uint8_t* data_base = static_cast<const uint8_t*>(p) + ple_hdr.data_offset;
      for (uint32_t h = 0; h < ple_hdr.num_heads; ++h) {
        ple_head_ptrs[h] = data_base + ple_hdr.head_offsets[h] * ple_hdr.row_stride;
      }
    } else if (mode == PleMemMode::EmmcMmap) {
      void* p = ::mmap(nullptr, static_cast<size_t>(fbytes), PROT_READ, MAP_SHARED, fd, 0);
      if (p == MAP_FAILED) {
        std::fprintf(stderr, "[q4f] on-demand mmap failed for %s (%llu B)\n", path.c_str(),
                     static_cast<unsigned long long>(fbytes));
        ::close(fd);
        return false;
      }
      ::madvise(p, static_cast<size_t>(fbytes), MADV_RANDOM);
      ::close(fd);
      ple_host_mmap = p;
      ple_host_mmap_size = static_cast<size_t>(fbytes);
      const uint8_t* data_base = static_cast<const uint8_t*>(p) + ple_hdr.data_offset;
      for (uint32_t h = 0; h < ple_hdr.num_heads; ++h) {
        ple_head_ptrs[h] = data_base + ple_hdr.head_offsets[h] * ple_hdr.row_stride;
      }
    } else if (mode == PleMemMode::EmmcDirect) {
      ::close(fd);
      const uint64_t cache_mb = ple_cache_mb();
      const char* bp_env = std::getenv("CV_Q4F_PLE_BIGRAM_PCT");
      int bigram_pct = (bp_env && bp_env[0]) ? std::atoi(bp_env) : 60;
      const char* th_env = std::getenv("CV_Q4F_PLE_IO_THREADS");
      int io_threads = (th_env && th_env[0]) ? std::atoi(th_env) : 4;
      if (io_threads < 1) io_threads = 1;
      if (io_threads > 16) io_threads = 16;
      const char* align_env = std::getenv("CV_Q4F_PLE_DIRECT_ALIGN");
      size_t req_align = (align_env && align_env[0]) ? static_cast<size_t>(std::strtoull(align_env, nullptr, 10)) : 512u;
      const char* io_env = std::getenv("CV_Q4F_PLE_IO_BACKEND");
      std::string io_pref = (io_env && io_env[0]) ? std::string(io_env) : std::string("auto");

      const char* pfa_env = std::getenv("CV_Q4F_PLE_PREFILL_ASYNC");
      prefill_async_enabled = !(pfa_env && std::strcmp(pfa_env, "0") == 0);
      const char* l0ov_env = std::getenv("CV_Q4F_NO_L0_PLE_OVERLAP");
      l0_ple_overlap_enabled = !(l0ov_env && std::strcmp(l0ov_env, "1") == 0);
      const char* lba_env = std::getenv("CV_Q4F_PLE_LBA_SORT");
      prefill_lba_sort = !(lba_env && std::strcmp(lba_env, "0") == 0);

      if (!fg_ple_io.open(path, fbytes, ple_hdr.data_offset, ple_hdr.row_stride, io_threads, req_align, io_pref)) {
        return false;
      }
      if (!bg_ple_io.open(path, fbytes, ple_hdr.data_offset, ple_hdr.row_stride, std::min(io_threads, 4), req_align, io_pref)) {
        fg_ple_io.close();
        return false;
      }

      if (cache_mb > 0) {
        const uint32_t bi_boundary =
            (ple_hdr.num_heads >= 2u) ? static_cast<uint32_t>(ple_hdr.head_offsets[ple_hdr.num_heads / 2u]) : 0u;
        const char* placement = std::getenv("CV_Q4F_PLE_CACHE_VPP");
        const bool use_vpp = placement && std::strcmp(placement, "1") == 0;
        if (use_vpp && cache_mb > 2048) {
          std::fprintf(stderr, "[q4f] VPP PLE cache supports at most 2048 MiB\n");
          return false;
        }
        const uint64_t budget = cache_mb << 20;
        void* rows = nullptr;
        const size_t bytes = use_vpp ? PleRowCache::payload_bound(budget, ple_hdr.row_stride) : 0;
        if (use_vpp) {
          bm_device_mem_t cache{};
          if (!alloc_mapped_raw(owned_mapped, &cache, &rows, bytes, true, /*vpp_only=*/true)) {
            std::fprintf(stderr, "[q4f] unable to reserve %zu bytes in VPP for the PLE cache\n", bytes);
            return false;
          }
          ple_cache_vpp = cache;
        }
        if (!ple_row_cache.init(budget, ple_hdr.row_stride, bi_boundary, bigram_pct,
                                static_cast<uint8_t*>(rows), bytes))
          return false;
      }

      // Hot cache snapshot path (1B / O5): prefer explicit env, else .ple_hot_cache_v1.bin,
      // falling back to offline prior ple_hot_init_v1.bin (supports 96 MB..1 GB priors seamlessly).
      const char* hc_env = std::getenv("CV_Q4F_PLE_HOT_CACHE");
      if (hc_env && hc_env[0]) {
        if (std::strcmp(hc_env, "0") != 0 && std::strcmp(hc_env, "off") != 0 && std::strcmp(hc_env, "none") != 0) {
          hot_cache_path = (hc_env[0] == '/') ? std::string(hc_env) : (base_dir + "/" + std::string(hc_env));
        }
      } else {
        const std::string runtime_hot = base_dir + "/.ple_hot_cache_v1.bin";
        const std::string init_hot = base_dir + "/ple_hot_init_v1.bin";
        struct stat st_hot{};
        if (::stat(runtime_hot.c_str(), &st_hot) == 0 && S_ISREG(st_hot.st_mode)) {
          hot_cache_path = runtime_hot;
        } else if (::stat(init_hot.c_str(), &st_hot) == 0 && S_ISREG(st_hot.st_mode)) {
          hot_cache_path = init_hot;
        } else {
          hot_cache_path = runtime_hot;
        }
      }
      const char* hs_env = std::getenv("CV_Q4F_PLE_HOT_SAVE");
      hot_cache_auto_save = (hs_env && std::strcmp(hs_env, "1") == 0);
      const char* hsm_env = std::getenv("CV_Q4F_PLE_HOT_SAVE_MAX_MB");
      if (hsm_env && hsm_env[0]) {
        hot_cache_save_max_bytes = static_cast<uint64_t>(std::strtoull(hsm_env, nullptr, 10)) * 1024ull * 1024ull;
      }

      // Speculative prefetch config & offline static transition table (P2)
      const char* sp_env = std::getenv("CV_Q4F_PLE_SPEC_PREFETCH");
      if (sp_env && sp_env[0]) {
        spec_prefetch_enabled = (std::strcmp(sp_env, "1") == 0) && ple_row_cache.enabled();
      } else {
        spec_prefetch_enabled = ple_row_cache.enabled();
      }
      const char* sb_env = std::getenv("CV_Q4F_PLE_SPEC_BUDGET_MS");
      if (sb_env && sb_env[0]) {
        spec_budget_ms = std::max(0.0, std::min(20.0, std::atof(sb_env)));
      }
      const char* sk_env = std::getenv("CV_Q4F_PLE_SPEC_TOPK");
      if (sk_env && sk_env[0]) {
        spec_topk = std::max(1, std::min(12, std::atoi(sk_env)));
      }
      const char* tt_env = std::getenv("CV_Q4F_PLE_TRANS_TABLE");
      std::string trans_path;
      if (tt_env && tt_env[0]) {
        if (std::strcmp(tt_env, "0") != 0 && std::strcmp(tt_env, "off") != 0 && std::strcmp(tt_env, "none") != 0) {
          trans_path = (tt_env[0] == '/') ? std::string(tt_env) : (base_dir + "/" + std::string(tt_env));
        }
      } else {
        trans_path = base_dir + "/ple_trans_v1.bin";
      }
      if (!trans_path.empty() && ple_trans_table.open(trans_path)) {
        std::fprintf(stderr, "[q4f] loaded static transition table: %s (%.2f MiB)\n",
                     trans_path.c_str(), static_cast<double>(ple_trans_table.memory_bytes()) / (1024.0 * 1024.0));
      }

      if (spec_prefetch_enabled) {
        start_spec_worker();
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
    reset_ple_stats();
    return true;
  }

  void reset_ple_stats() {
    ple_stats = CvQ4fPleStats{};
    ple_stats.cache_capacity_rows = ple_row_cache.capacity_rows();
    ple_stats.cache_used_rows = ple_row_cache.used_rows();
    ple_stats.cache_bytes = ple_row_cache.memory_bytes();
    ple_stats.io_uring_active = (ple_mem_mode == PleMemMode::EmmcDirect && fg_ple_io.using_io_uring()) ? 1u : 0u;
    ple_stats.direct_align_bytes = (ple_mem_mode == PleMemMode::EmmcDirect) ? fg_ple_io.align_bytes() : 0u;
    ple_stats.warmup_loaded_rows = warmup_loaded_rows.load(std::memory_order_acquire);
    ple_stats.warmup_done = warmup_done.load(std::memory_order_acquire) ? 1u : 0u;
    spec_prefetch_rows_atomic.store(0, std::memory_order_relaxed);
    spec_budget_cutoffs_atomic.store(0, std::memory_order_relaxed);
    spec_bg_calls_atomic.store(0, std::memory_order_relaxed);
    spec_bg_bytes_atomic.store(0, std::memory_order_relaxed);
  }

  bool lookup_ple_token(int32_t tok, int32_t prev, int32_t older, uint16_t* dst_2048_bf16, bool check_spec_rescue) {
    if (ple_mem_mode != PleMemMode::EmmcDirect) {
      ple_lookup_token_bf16(ple_hdr, ple_head_ptrs, tok, prev, older, dst_2048_bf16);
      ple_stats.lookups += ple_hdr.num_heads;
      ple_stats.hits += ple_hdr.num_heads;
      ple_stats.bigram_lookups += ple_hdr.num_heads / 2u;
      ple_stats.bigram_hits += ple_hdr.num_heads / 2u;
      ple_stats.trigram_lookups += ple_hdr.num_heads / 2u;
      ple_stats.trigram_hits += ple_hdr.num_heads / 2u;
      return true;
    }

    std::vector<uint32_t> rescued_set;
    if (check_spec_rescue && spec_prefetch_enabled) {
      std::lock_guard<std::mutex> mlk(spec_meta_mu);
      if (spec_last_prev0 == older && spec_last_prev1 == prev && spec_last_num_cands > 0) {
        ple_stats.spec_steps += 1;
        for (int i = 0; i < spec_last_num_cands; ++i) {
          if (spec_last_cands[i] == tok) {
            ple_stats.spec_cand_hits += 1;
            break;
          }
        }
        rescued_set = spec_last_fetched;
      }
    }

    uint32_t rows[kPleMaxHeads];
    ple_hash_window(ple_hdr, tok, prev, older, rows);
    uint8_t row_bufs[kPleMaxHeads][kPleBf16RowStride];
    struct MissItem {
      uint32_t grow;
      uint32_t head;
    };
    MissItem misses_arr[kPleMaxHeads];
    size_t n_miss = 0;
    const uint32_t nh = ple_hdr.num_heads;
    const uint32_t half = nh / 2u;
    for (uint32_t h = 0; h < nh; ++h) {
      const uint32_t grow = static_cast<uint32_t>(ple_hdr.head_offsets[h] + rows[h]);
      if (h < half) ple_stats.bigram_lookups += 1;
      else ple_stats.trigram_lookups += 1;
      if (ple_row_cache.lookup(grow, row_bufs[h])) {
        ple_stats.hits += 1;
        if (h < half) ple_stats.bigram_hits += 1;
        else ple_stats.trigram_hits += 1;
        for (uint32_t rg : rescued_set) {
          if (rg == grow) {
            ple_stats.spec_rescued_rows += 1;
            break;
          }
        }
      } else {
        misses_arr[n_miss++] = MissItem{grow, h};
      }
    }
    ple_stats.lookups += nh;
    ple_stats.misses += n_miss;
    if (n_miss > 0) {
      if (prefill_lba_sort && n_miss > 1) {
        std::sort(misses_arr, misses_arr + n_miss,
                  [](const MissItem& a, const MissItem& b) { return a.grow < b.grow; });
      }
      uint32_t miss_grows[kPleMaxHeads];
      uint8_t miss_data[kPleMaxHeads * kPleBf16RowStride];
      for (size_t m = 0; m < n_miss; ++m) miss_grows[m] = misses_arr[m].grow;
      const double tr0 = now_us();
      if (!fg_ple_io.read_batch(miss_grows, miss_data, n_miss,
                                &ple_stats.pread_calls, &ple_stats.pread_bytes)) {
        return false;
      }
      const double dt_row = (now_us() - tr0) / static_cast<double>(n_miss);
      {
        std::lock_guard<std::mutex> mlk(spec_meta_mu);
        ema_row_us = ema_row_us * 0.85 + dt_row * 0.15;
      }
      for (size_t m = 0; m < n_miss; ++m) {
        const uint8_t* src = miss_data + m * ple_hdr.row_stride;
        ple_row_cache.insert(miss_grows[m], src, /*mark_ref=*/true);
        std::memcpy(row_bufs[misses_arr[m].head], src, ple_hdr.row_stride);
      }
      ple_stats.cache_used_rows = ple_row_cache.used_rows();
    }
    for (uint32_t h = 0; h < nh; ++h) {
      ple_unpack_row_bf16(ple_hdr, row_bufs[h], dst_2048_bf16 + h * 128u);
    }
    return true;
  }

  // Batch lookup & unpack for n prefill tokens using LBA-sorted O_DIRECT reads.
  // Can be executed either synchronously on foreground or asynchronously on a background thread
  // targeting the alternate pf_ple_vaddr bank (or QSA lookahead staging ring)!
  struct BatchPleDelta {
    uint64_t lookups = 0;
    uint64_t hits = 0;
    uint64_t misses = 0;
    uint64_t bigram_lookups = 0;
    uint64_t bigram_hits = 0;
    uint64_t trigram_lookups = 0;
    uint64_t trigram_hits = 0;
    uint64_t pread_calls = 0;
    uint64_t pread_bytes = 0;
    double elapsed_us = 0.0;
  };

  bool fill_ple_batch_direct(const int32_t* ple_wins, int n, uint16_t* dst_ple_bf16,
                             PleIoBackend& io, BatchPleDelta* out_delta) {
    const double t0 = now_us();
    const uint32_t nh = ple_hdr.num_heads;
    const uint32_t half = nh / 2u;
    const uint32_t stride = ple_hdr.row_stride;
    const size_t total = size_t(n) * nh;
    std::vector<uint8_t> raw_rows(total * stride);
    std::vector<uint32_t> miss_grows;
    std::vector<std::pair<size_t, size_t>> miss_targets;
    std::unordered_map<uint32_t, size_t> miss_map;
    miss_grows.reserve(total);
    miss_targets.reserve(total);
    miss_map.reserve(total);

    BatchPleDelta d{};
    uint32_t rows[kPleMaxHeads];
    for (int i = 0; i < n; ++i) {
      ple_hash_window(ple_hdr,
                      ple_wins[size_t(i) * 3 + 0],
                      ple_wins[size_t(i) * 3 + 1],
                      ple_wins[size_t(i) * 3 + 2],
                      rows);
      for (uint32_t h = 0; h < nh; ++h) {
        const size_t slot = size_t(i) * nh + h;
        const uint32_t grow = static_cast<uint32_t>(ple_hdr.head_offsets[h] + rows[h]);
        if (h < half) d.bigram_lookups += 1;
        else d.trigram_lookups += 1;
        if (ple_row_cache.lookup(grow, raw_rows.data() + slot * stride)) {
          d.hits += 1;
          if (h < half) d.bigram_hits += 1;
          else d.trigram_hits += 1;
        } else {
          d.misses += 1;
          auto it = miss_map.find(grow);
          if (it == miss_map.end()) {
            size_t uid = miss_grows.size();
            miss_grows.push_back(grow);
            miss_map.emplace(grow, uid);
            miss_targets.emplace_back(slot, uid);
          } else {
            miss_targets.emplace_back(slot, it->second);
          }
        }
      }
    }
    d.lookups = total;
    if (!miss_grows.empty()) {
      const size_t ucnt = miss_grows.size();
      std::vector<size_t> order(ucnt);
      for (size_t u = 0; u < ucnt; ++u) order[u] = u;
      if (prefill_lba_sort && ucnt > 1) {
        std::sort(order.begin(), order.end(),
                  [&](size_t a, size_t b) { return miss_grows[a] < miss_grows[b]; });
      }
      std::vector<uint32_t> sorted_grows(ucnt);
      std::vector<size_t> inv_order(ucnt);
      for (size_t pos = 0; pos < ucnt; ++pos) {
        sorted_grows[pos] = miss_grows[order[pos]];
        inv_order[order[pos]] = pos;
      }
      std::vector<uint8_t> miss_buf(ucnt * stride);
      if (!io.read_batch(sorted_grows.data(), miss_buf.data(), ucnt, &d.pread_calls, &d.pread_bytes)) {
        return false;
      }
      for (size_t pos = 0; pos < ucnt; ++pos) {
        ple_row_cache.insert(sorted_grows[pos], miss_buf.data() + pos * stride, /*mark_ref=*/true);
      }
      for (const auto& mt : miss_targets) {
        const size_t sorted_pos = inv_order[mt.second];
        std::memcpy(raw_rows.data() + mt.first * stride, miss_buf.data() + sorted_pos * stride, stride);
      }
    }
    uint16_t tmp_ple[kHidden];
    for (int i = 0; i < n; ++i) {
      for (uint32_t h = 0; h < nh; ++h) {
        const size_t slot = size_t(i) * nh + h;
        ple_unpack_row_bf16(ple_hdr, raw_rows.data() + slot * stride, tmp_ple + h * 128u);
      }
      std::memcpy(dst_ple_bf16 + size_t(i) * kHidden, tmp_ple, kHidden * 2);
    }
    d.elapsed_us = now_us() - t0;
    if (out_delta) *out_delta = d;
    return true;
  }

  void merge_batch_ple_delta(const BatchPleDelta& d, int n_tokens) {
    ple_stats.lookups += d.lookups;
    ple_stats.hits += d.hits;
    ple_stats.misses += d.misses;
    ple_stats.bigram_lookups += d.bigram_lookups;
    ple_stats.bigram_hits += d.bigram_hits;
    ple_stats.trigram_lookups += d.trigram_lookups;
    ple_stats.trigram_hits += d.trigram_hits;
    ple_stats.pread_calls += d.pread_calls;
    ple_stats.pread_bytes += d.pread_bytes;
    ple_stats.last_prefill_ple_us = d.elapsed_us;
    ple_stats.prefill_tokens += static_cast<uint64_t>(n_tokens);
    ple_stats.cache_used_rows = ple_row_cache.used_rows();
  }

  ~FastEngine() {
    stop_background_workers();
    if (hot_cache_auto_save && ple_mem_mode == PleMemMode::EmmcDirect &&
        ple_row_cache.enabled() && !hot_cache_path.empty() && hot_cache_save_max_bytes > 0) {
      ple_row_cache.save_hot_snapshot(hot_cache_path, ple_hdr, ple_bytes_loaded, hot_cache_save_max_bytes);
    }
    ple_trans_table.close();
    fg_ple_io.close();
    bg_ple_io.close();
    ple_row_cache.clear();
    // CPU-only cached mapping. Drain dirty lines before returning the
    // allocation to the heap. All PLE I/O workers have already joined.
    if (dev && ple_cache_vpp.size)
      bm_mem_flush_partial_device_mem(dev, &ple_cache_vpp, 0, ple_cache_vpp.size);
    if (ple_host_mmap) {
      ::munmap(ple_host_mmap, ple_host_mmap_size);
      ple_host_mmap = nullptr;
    }
    embed.close();
    // Park active slot back into slots map and strictly unmap/free every per-slot ION buffer first!
    if (active_slot_id >= 0) {
      auto it_act = slots.find(active_slot_id);
      if (it_act != slots.end()) {
        swap_slot_with_active(*it_act->second);
      }
      active_slot_id = -1;
    }
    for (auto& kv : slots) {
      if (kv.second) free_slot(*kv.second);
    }
    slots.clear();
    free_active_ion_kv();
    // Strictly unmap every engine-owned ION mmap before freeing its device memory!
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
    if (rt) {
      try {
        bmrt_destroy(rt);
      } catch (const std::exception& ex) {
        std::fprintf(stderr, "[q4f] bmrt_destroy threw on teardown (absorbed): %s\n", ex.what());
      }
      rt = nullptr;
    }
    // Keep dev handle alive for the process lifetime: libbmrt's process-wide singleton
    // MemoryManager::Instance(bm_handle_t) caches the first handle passed to bmrt_create()
    // via std::call_once; freeing it causes a UAF segfault on any subsequent cv_q4f_open().
    dev = nullptr;
  }

  int pick_stage_idx(int s, int pos) const {
    const auto& wins = stage_wins[s];
    for (size_t i = 0; i < wins.size(); ++i) {
      if (wins[i] > pos) return static_cast<int>(i);
    }
    return static_cast<int>(wins.size()) - 1;
  }

  bool sync_dev() {
    if (plan_.sync(dev) != BM_SUCCESS) {
      hw_fault = true;
      failed = true;
      return false;
    }
    return true;
  }

  bool launch(const bm_net_info_t* net, const bm_tensor_t* ins, bm_tensor_t* outs) {
    if (trace) {
      std::fprintf(stderr, "[q4f] launch %s (in=%d out=%d)\n", net->name, net->input_num, net->output_num);
      std::fflush(stderr);
    }
    bool ok = plan_.launch(rt, net->name, ins, net->input_num, outs, net->output_num, true, true);
    if (!ok) {
      std::fprintf(stderr, "[q4f] launch FAILED %s\n", net->name);
      std::fflush(stderr);
      hw_fault = true;
      failed = true;
      return false;
    }
    if (sync_each) {
      bm_status_t st = plan_.sync(dev);
      if (trace) {
        std::fprintf(stderr, "[q4f]   sync %s rc=%d\n", net->name, int(st));
        std::fflush(stderr);
      }
      if (st != BM_SUCCESS) {
        hw_fault = true;
        failed = true;
        return false;
      }
      return true;
    }
    return true;
  }

  bool reset() {
    if (failed) return false;
    invalidate_dec_mask_cache();
    wait_spec_idle();
    {
      std::lock_guard<std::mutex> mlk(spec_meta_mu);
      spec_last_num_cands = 0;
      spec_last_prev0 = -1;
      spec_last_prev1 = -1;
      spec_last_fetched.clear();
    }
    session_trans.clear();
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
    qsa_tail_valid_start = -1;
    qsa_tail_valid_rows = 0;
    ion_kv_archived_len = 0;
    ion_qsa_keys_synced = 0;
    if (ion_kv_active) {
      if (ion_kv_groups_cap > 0 && ion_kv_dirty_rows > 0) {
        const int clear_rows = std::min(ion_kv_dirty_rows, ion_kv_groups_cap * kQsaGroup);
        if (!zero_ion_kv_range(ion_hk_arch, ion_hv_arch, 0, size_t(clear_rows) * kKvRowBytes)) {
          return false;
        }
        ion_kv_zeroed_end = std::max(ion_kv_zeroed_end, clear_rows);
      }
      ion_kv_dirty_rows = 0;
      if (ion_qsa_keys_cap > 0) {
        const size_t qk_b = align_4k(size_t(ion_qsa_keys_cap) * 128u * 2u);
        for (int s = 0; s < kNumStages; ++s) {
          if (ion_qsa_keys_vaddr[s]) {
            std::memset(ion_qsa_keys_vaddr[s], 0, qk_b);
            if (!flush_cached(ion_qsa_keys[s], qk_b)) return false;
          }
        }
      }
    }
    cos_hist.clear();
    sin_hist.clear();
    for (int s = 0; s < kNumStages; ++s) {
      qsa_prev_top[s].clear();
      mixed_hist[s].clear();
      host_hk[s].clear(3);
      host_hv[s].clear(3);
      qsa_compressed[s].clear();
      qsa_compressed_bf16[s].clear();
      if (qsa_compressed[s].capacity() > size_t(max_stage_win / kQsaGroup + 1025) * 128) {
        std::vector<float>().swap(qsa_compressed[s]);
        std::vector<uint16_t>().swap(qsa_compressed_bf16[s]);
      }
      if (qsa_tail_mixed_vaddr[s]) {
        std::memset(qsa_tail_mixed_vaddr[s], 0, 4u * kHidden * 2u);
        if (!flush_cached(qsa_tail_mixed_buf[s], 4u * kHidden * 2u)) return false;
      }
    }
    invalidate_qsa_slot_cache();
    // Zero device states (working KV is Cached mmap, QSA keys are WC mmap)
    const size_t kv_dev_bytes = size_t(kv_dev_cap) * kKvRowBytes;
    std::vector<uint8_t> z(kRecElems * 2, 0);
    for (int s = 0; s < kNumStages; ++s) {
      const size_t sb = size_t(kLinearPerStage) * kConvDim * kConvK * 2;
      if (bm_memcpy_s2d_partial(dev, conv_stage_buf[0][s], z.data(), static_cast<unsigned int>(sb)) != BM_SUCCESS) return false;
    }
    for (int i = 0; i < kNumLinear; ++i) {
      std::memset(rec_vaddr[i], 0, kRecElems * 2);
      if (!flush_cached(rec_buf[i], kRecElems * 2)) return false;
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

  // Flush device KV [host_kv_len .. length) into Host-RAM 128K archive when entering QSA (pos >= 2048).
  bool ensure_host_kv_archived() {
    if (host_kv_len >= length) return true;
    if (host_kv_len < 0 || length > max_stage_win) return false;
    const size_t start_row = static_cast<size_t>(host_kv_len);
    const size_t add_rows = static_cast<size_t>(length - host_kv_len);
    const size_t off_bytes = start_row * kKvRowBytes;
    const size_t add_bytes = add_rows * kKvRowBytes;
    for (int s = 0; s < kNumStages; ++s) {
      host_hk[s].resize_rows(size_t(length));
      host_hv[s].resize_rows(size_t(length));
      if (add_bytes > 0) {
        if (bm_mem_invalidate_partial_device_mem(dev, &hk_buf[s], static_cast<unsigned int>(off_bytes),
                                                 static_cast<unsigned int>(add_bytes)) != BM_SUCCESS ||
            bm_mem_invalidate_partial_device_mem(dev, &hv_buf[s], static_cast<unsigned int>(off_bytes),
                                                 static_cast<unsigned int>(add_bytes)) != BM_SUCCESS) {
          return false;
        }
        host_hk[s].write_rows(start_row, static_cast<const uint8_t*>(hk_vaddr[s]) + off_bytes, add_rows);
        host_hv[s].write_rows(start_row, static_cast<const uint8_t*>(hv_vaddr[s]) + off_bytes, add_rows);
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

  // Launch Single-token RoPE Gather table (legacy 61-net): pos[1] -> cos_bf16, sin_bf16, cos_f32, sin_f32.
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

  // Launch ple_quad_0..3 (legacy 61-net)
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
      if (!launch(net, &in0, &out0) || plan_.sync(dev) != BM_SUCCESS) return false;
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
      if (!launch(net, ins, &out0) || plan_.sync(dev) != BM_SUCCESS) return false;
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

    if (conv_packed) {
      bm_tensor_t ins[12];
      ins[0] = make_t(res_in, net->input_dtypes[0], st.input_shapes[0]);
      ins[1] = make_t(conv_stage_buf[cb_in][s], net->input_dtypes[1], st.input_shapes[1]);
      ins[2] = make_t(rec_buf[l0 + 0], net->input_dtypes[2], st.input_shapes[2]);
      ins[3] = make_t(rec_buf[l0 + 1], net->input_dtypes[3], st.input_shapes[3]);
      ins[4] = make_t(rec_buf[l0 + 2], net->input_dtypes[4], st.input_shapes[4]);
      ins[5] = make_t(cos_m, net->input_dtypes[5], st.input_shapes[5]);
      ins[6] = make_t(sin_m, net->input_dtypes[6], st.input_shapes[6]);
      ins[7] = make_t(mask_m, net->input_dtypes[7], st.input_shapes[7]);
      ins[8] = make_t(view_mem(hk_buf[s], 0, static_cast<size_t>(win) * kKvRowBytes),
                      net->input_dtypes[8], st.input_shapes[8]);
      ins[9] = make_t(view_mem(hv_buf[s], 0, static_cast<size_t>(win) * kKvRowBytes),
                      net->input_dtypes[9], st.input_shapes[9]);
      bm_tensor_t outs[6];
      outs[0] = make_t(res_out, net->output_dtypes[0], st.output_shapes[0]);
      outs[1] = make_t(conv_stage_buf[cb_out][s], net->output_dtypes[1], st.output_shapes[1]);
      outs[2] = make_t(k_out_m, net->output_dtypes[2], st.output_shapes[2]);
      outs[3] = make_t(v_out_m, net->output_dtypes[3], st.output_shapes[3]);
      if (s == 0) {
        ins[10] = make_t(ple_emb_m, net->input_dtypes[10], st.input_shapes[10]);
        ins[11] = make_t(ple_hist_buf[pb_in], net->input_dtypes[11], st.input_shapes[11]);
        const bool ple_first = (st.output_shapes[4].num_dims >= 2 && st.output_shapes[4].dims[1] == kPleHistCols);
        if (ple_first) {
          outs[4] = make_t(ple_hist_buf[pb_out], net->output_dtypes[4], st.output_shapes[4]);
          outs[5] = make_t(mixed_out_m, net->output_dtypes[5], st.output_shapes[5]);
        } else {
          outs[4] = make_t(mixed_out_m, net->output_dtypes[4], st.output_shapes[4]);
          outs[5] = make_t(ple_hist_buf[pb_out], net->output_dtypes[5], st.output_shapes[5]);
        }
      } else {
        outs[4] = make_t(mixed_out_m, net->output_dtypes[4], st.output_shapes[4]);
      }
      return launch(net, ins, outs);
    }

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

  // O6+O9: Half-layer shifted Head (L0..L2 linear + L3_PreFA, 17 IOs <= 26 IO_TAG)
  bool launch_shift_head(bm_device_mem_t res_in, bm_device_mem_t res_out,
                         bm_device_mem_t qg_out, bm_device_mem_t ainj_out,
                         bm_device_mem_t k_out_m, bm_device_mem_t v_out_m,
                         bm_device_mem_t mixed_out_m,
                         bm_device_mem_t cos_m, bm_device_mem_t sin_m,
                         bm_device_mem_t ple_emb_m,
                         int cb_in, int cb_out, int pb_in, int pb_out) {
    const auto* net = shift_head_net;
    const auto& st = net->stages[0];
    bm_tensor_t ins[9] = {
        make_t(res_in, net->input_dtypes[0], st.input_shapes[0]),
        make_t(conv_stage_buf[cb_in][0], net->input_dtypes[1], st.input_shapes[1]),
        make_t(rec_buf[0], net->input_dtypes[2], st.input_shapes[2]),
        make_t(rec_buf[1], net->input_dtypes[3], st.input_shapes[3]),
        make_t(rec_buf[2], net->input_dtypes[4], st.input_shapes[4]),
        make_t(cos_m, net->input_dtypes[5], st.input_shapes[5]),
        make_t(sin_m, net->input_dtypes[6], st.input_shapes[6]),
        make_t(ple_emb_m, net->input_dtypes[7], st.input_shapes[7]),
        make_t(ple_hist_buf[pb_in], net->input_dtypes[8], st.input_shapes[8]),
    };
    bm_tensor_t outs[8];
    outs[0] = make_t(res_out, net->output_dtypes[0], st.output_shapes[0]);
    outs[1] = make_t(conv_stage_buf[cb_out][0], net->output_dtypes[1], st.output_shapes[1]);
    outs[2] = make_t(qg_out, net->output_dtypes[2], st.output_shapes[2]);
    outs[3] = make_t(k_out_m, net->output_dtypes[3], st.output_shapes[3]);
    outs[4] = make_t(v_out_m, net->output_dtypes[4], st.output_shapes[4]);
    outs[5] = make_t(ainj_out, net->output_dtypes[5], st.output_shapes[5]);
    const bool ple_first = (st.output_shapes[6].num_dims >= 2 && st.output_shapes[6].dims[1] == kPleHistCols);
    if (ple_first) {
      outs[6] = make_t(ple_hist_buf[pb_out], net->output_dtypes[6], st.output_shapes[6]);
      outs[7] = make_t(mixed_out_m, net->output_dtypes[7], st.output_shapes[7]);
    } else {
      outs[6] = make_t(mixed_out_m, net->output_dtypes[6], st.output_shapes[6]);
      outs[7] = make_t(ple_hist_buf[pb_out], net->output_dtypes[7], st.output_shapes[7]);
    }
    return launch(net, ins, outs);
  }

  // O6+O9: Half-layer shifted Stage s=0..8 (L(4s+3)_FA_Post zero-Concat mk=win + L(4s+4..4s+6) + L(4s+7)_PreFA, 19 IOs)
  bool launch_shift_stage(int s, int st_idx,
                          bm_device_mem_t res_in, bm_device_mem_t res_out,
                          bm_device_mem_t qg_in, bm_device_mem_t ainj_in,
                          bm_device_mem_t qg_out, bm_device_mem_t ainj_out,
                          bm_device_mem_t k_next_out_m, bm_device_mem_t v_next_out_m,
                          bm_device_mem_t mixed_next_out_m,
                          bm_device_mem_t cos_m, bm_device_mem_t sin_m, bm_device_mem_t mask_m,
                          int cb_in, int cb_out, bool gather = false) {
    const auto* net = shift_stage_net[s];
    const auto& st = net->stages[st_idx];
    const int win = stage_wins[s][st_idx];
    const int l_next = (s + 1) * kLinearPerStage;
    bm_tensor_t ins[13] = {
        make_t(res_in, net->input_dtypes[0], st.input_shapes[0]),
        make_t(qg_in, net->input_dtypes[1], st.input_shapes[1]),
        make_t(ainj_in, net->input_dtypes[2], st.input_shapes[2]),
        make_t(view_mem(hk_buf[s], 0, size_t(win) * kKvRowBytes), net->input_dtypes[3], st.input_shapes[3]),
        make_t(view_mem(hv_buf[s], 0, size_t(win) * kKvRowBytes), net->input_dtypes[4], st.input_shapes[4]),
        make_t(mask_m, net->input_dtypes[5], st.input_shapes[5]),
        make_t(conv_stage_buf[cb_in][s + 1], net->input_dtypes[6], st.input_shapes[6]),
        make_t(rec_buf[l_next + 0], net->input_dtypes[7], st.input_shapes[7]),
        make_t(rec_buf[l_next + 1], net->input_dtypes[8], st.input_shapes[8]),
        make_t(rec_buf[l_next + 2], net->input_dtypes[9], st.input_shapes[9]),
        make_t(cos_m, net->input_dtypes[10], st.input_shapes[10]),
        make_t(sin_m, net->input_dtypes[11], st.input_shapes[11]),
    };
    bm_tensor_t outs[7] = {
        make_t(res_out, net->output_dtypes[0], st.output_shapes[0]),
        make_t(conv_stage_buf[cb_out][s + 1], net->output_dtypes[1], st.output_shapes[1]),
        make_t(qg_out, net->output_dtypes[2], st.output_shapes[2]),
        make_t(k_next_out_m, net->output_dtypes[3], st.output_shapes[3]),
        make_t(v_next_out_m, net->output_dtypes[4], st.output_shapes[4]),
        make_t(ainj_out, net->output_dtypes[5], st.output_shapes[5]),
        make_t(mixed_next_out_m, net->output_dtypes[6], st.output_shapes[6]),
    };
    if (gather) return launch_window(qsa_shift_net[s], ion_kv_groups_cap, ion_hk_arch[s],
                                     ion_hv_arch[s], qsa_kv_idx_buf, 3, ins, outs);
    return launch(net, ins, outs);
  }

  // O6+O9: Half-layer shifted Tail (L39_FA_Post zero-Concat mk=win, 7 IOs)
  bool launch_shift_tail(int st_idx,
                         bm_device_mem_t res_in, bm_device_mem_t res_out,
                         bm_device_mem_t qg_in, bm_device_mem_t ainj_in,
                         bm_device_mem_t mask_m, bool gather = false) {
    const auto* net = shift_tail_net;
    const auto& st = net->stages[st_idx];
    const int win = stage_wins[kNumStages - 1][st_idx];
    bm_tensor_t ins[7] = {
        make_t(res_in, net->input_dtypes[0], st.input_shapes[0]),
        make_t(qg_in, net->input_dtypes[1], st.input_shapes[1]),
        make_t(ainj_in, net->input_dtypes[2], st.input_shapes[2]),
        make_t(view_mem(hk_buf[kNumStages - 1], 0, size_t(win) * kKvRowBytes), net->input_dtypes[3], st.input_shapes[3]),
        make_t(view_mem(hv_buf[kNumStages - 1], 0, size_t(win) * kKvRowBytes), net->input_dtypes[4], st.input_shapes[4]),
        make_t(mask_m, net->input_dtypes[5], st.input_shapes[5]),
    };
    bm_tensor_t out0 = make_t(res_out, net->output_dtypes[0], st.output_shapes[0]);
    constexpr int s = kNumStages - 1;
    if (gather) return launch_window(qsa_shift_net[s], ion_kv_groups_cap, ion_hk_arch[s],
                                     ion_hv_arch[s], qsa_kv_idx_buf, 3, ins, &out0);
    return launch(net, ins, &out0);
  }

  // O6: static IO_TAG QSA KV block gather (N=513 Decode / N=576 Prefill)
  bool launch_qsa_kv_gather(int s, int dst_bank_s, int N, bm_device_mem_t idx_m) {
    if (!ion_kv_active || !qsa_kv_gather_net) return false;
    const int st_idx = pick_qsa_kv_gather_stage(ion_kv_groups_cap, N);
    if (st_idx < 0) return false;
    const auto* net = qsa_kv_gather_net;
    const auto& st = net->stages[st_idx];
    const size_t arch_bytes = size_t(ion_kv_groups_cap) * kQsaGroup * kKvRowBytes;
    const size_t sel_bytes = size_t(N) * kQsaGroup * kKvRowBytes;
    bm_tensor_t ins[3] = {
        make_t(view_mem(ion_hk_arch[s], 0, arch_bytes), net->input_dtypes[0], st.input_shapes[0]),
        make_t(view_mem(ion_hv_arch[s], 0, arch_bytes), net->input_dtypes[1], st.input_shapes[1]),
        make_t(view_mem(idx_m, 0, size_t(N) * 4u), net->input_dtypes[2], st.input_shapes[2]),
    };
    bm_tensor_t outs[2] = {
        make_t(view_mem(hk_buf[dst_bank_s], 0, sel_bytes), net->output_dtypes[0], st.output_shapes[0]),
        make_t(view_mem(hv_buf[dst_bank_s], 0, sel_bytes), net->output_dtypes[1], st.output_shapes[1]),
    };
    return launch(net, ins, outs);
  }

  bool launch_lm_head(bm_device_mem_t hidden) {
    return project(hidden, [this](auto net, auto in, auto out) { return launch(net, in, out); });
  }

  // Run qsa_group_{s} on 4 consecutive tokens using zero-copy ION mmap (supports both BF16 & legacy FP32 I/O)
  bool run_qsa_group(int s, const float* hidden4, const float* cos4, const float* sin4,
                     float* queries_4x4x128, float* comp_key_128) {
    const auto* net = qsa_group_net[s];
    const auto& st = net->stages[0];
    const size_t elem_b = qsa_group_is_bf16 ? 2u : 4u;
    const size_t cs_elem_b = qsa_group_cs_is_bf16 ? 2u : 4u;
    if (qsa_group_is_bf16) {
      uint16_t* hp = static_cast<uint16_t*>(qsa_hidden_vaddr);
      for (int i = 0; i < 4 * kHidden; ++i) hp[i] = f32_to_bf16(hidden4[i]);
    } else {
      std::memcpy(qsa_hidden_vaddr, hidden4, 4 * kHidden * 4);
    }
    if (qsa_group_cs_is_bf16) {
      uint16_t* cp = static_cast<uint16_t*>(qsa_cos_vaddr);
      uint16_t* sp = static_cast<uint16_t*>(qsa_sin_vaddr);
      for (int i = 0; i < 4 * kRopeDim; ++i) {
        cp[i] = f32_to_bf16(cos4[i]);
        sp[i] = f32_to_bf16(sin4[i]);
      }
    } else {
      std::memcpy(qsa_cos_vaddr, cos4, 4 * kRopeDim * 4);
      std::memcpy(qsa_sin_vaddr, sin4, 4 * kRopeDim * 4);
    }
    cpu_dsb_sy();
    bm_tensor_t ins[3] = {
        make_t(view_mem(qsa_hidden_dev, 0, 4u * kHidden * elem_b), net->input_dtypes[0], st.input_shapes[0]),
        make_t(view_mem(qsa_cos_dev, 0, 4u * kRopeDim * cs_elem_b), net->input_dtypes[1], st.input_shapes[1]),
        make_t(view_mem(qsa_sin_dev, 0, 4u * kRopeDim * cs_elem_b), net->input_dtypes[2], st.input_shapes[2]),
    };
    bm_tensor_t outs[2] = {
        make_t(view_mem(qsa_queries_dev, 0, 4u * 4u * 128u * elem_b), net->output_dtypes[0], st.output_shapes[0]),
        make_t(view_mem(qsa_comp_out_dev, 0, 128u * elem_b), net->output_dtypes[1], st.output_shapes[1]),
    };
    if (!launch(net, ins, outs) || plan_.sync(dev) != BM_SUCCESS) return false;
    if (queries_4x4x128) {
      if (qsa_group_is_bf16) {
        uint16_t tmp_q[4 * 4 * 128];
        if (!read_cached(qsa_queries_dev, qsa_queries_vaddr, tmp_q, sizeof(tmp_q))) return false;
        for (int i = 0; i < 4 * 4 * 128; ++i) queries_4x4x128[i] = bf16_to_f32(tmp_q[i]);
      } else {
        if (!read_cached(qsa_queries_dev, qsa_queries_vaddr, queries_4x4x128, 4 * 4 * 128 * 4)) return false;
      }
    }
    if (comp_key_128) {
      if (qsa_group_is_bf16) {
        uint16_t tmp_k[128];
        if (!read_cached(qsa_comp_out_dev, qsa_comp_out_vaddr, tmp_k, sizeof(tmp_k))) return false;
        for (int i = 0; i < 128; ++i) comp_key_128[i] = bf16_to_f32(tmp_k[i]);
      } else {
        if (!read_cached(qsa_comp_out_dev, qsa_comp_out_vaddr, comp_key_128, 128 * 4)) return false;
      }
    }
    return true;
  }

  // 8-core ARM NEON (and portable x86 fallback) QSA block scoring matching TPU qsa_select (bf16_matmul=True):
  // score[g] = sum_{h=0..3} max(0, dot(bf16(query_4x128[h]), bf16(keys[g]))) * (1/sqrt(128))
  // Reads BF16 mirrored keys (half DRAM traffic vs FP32) with exact TPU BF16 input quantization parity.
  void cpu_qsa_compute_scores(const float* query_4x128, const uint16_t* keys_bf16_gx128, int complete, float* out_scores) {
    static constexpr float kInvSqrt128 = 0.08838834764831845f;
    alignas(64) float q_bf[4 * 128];
    for (int i = 0; i < 4 * 128; ++i) q_bf[i] = bf16_to_f32(f32_to_bf16(query_4x128[i]));
    const float* q0 = q_bf + 0 * 128;
    const float* q1 = q_bf + 1 * 128;
    const float* q2 = q_bf + 2 * 128;
    const float* q3 = q_bf + 3 * 128;

    auto score_range = [&](int g_lo, int g_hi) {
      for (int g = g_lo; g < g_hi; ++g) {
        const uint16_t* k = keys_bf16_gx128 + size_t(g) * 128;
#if defined(__aarch64__)
        float32x4_t a0 = vdupq_n_f32(0.0f);
        float32x4_t a1 = vdupq_n_f32(0.0f);
        float32x4_t a2 = vdupq_n_f32(0.0f);
        float32x4_t a3 = vdupq_n_f32(0.0f);
        for (int d = 0; d < 128; d += 8) {
          uint16x8_t kb = vld1q_u16(k + d);
          float32x4_t kv0 = vreinterpretq_f32_u32(vshll_n_u16(vget_low_u16(kb), 16));
          float32x4_t kv1 = vreinterpretq_f32_u32(vshll_n_u16(vget_high_u16(kb), 16));
          a0 = vfmaq_f32(a0, vld1q_f32(q0 + d), kv0);
          a1 = vfmaq_f32(a1, vld1q_f32(q1 + d), kv0);
          a2 = vfmaq_f32(a2, vld1q_f32(q2 + d), kv0);
          a3 = vfmaq_f32(a3, vld1q_f32(q3 + d), kv0);
          a0 = vfmaq_f32(a0, vld1q_f32(q0 + d + 4), kv1);
          a1 = vfmaq_f32(a1, vld1q_f32(q1 + d + 4), kv1);
          a2 = vfmaq_f32(a2, vld1q_f32(q2 + d + 4), kv1);
          a3 = vfmaq_f32(a3, vld1q_f32(q3 + d + 4), kv1);
        }
        const float d0 = vaddvq_f32(a0);
        const float d1 = vaddvq_f32(a1);
        const float d2 = vaddvq_f32(a2);
        const float d3 = vaddvq_f32(a3);
#else
        float d0 = 0.0f, d1 = 0.0f, d2 = 0.0f, d3 = 0.0f;
        for (int d = 0; d < 128; ++d) {
          const float kv = bf16_to_f32(k[d]);
          d0 += q0[d] * kv;
          d1 += q1[d] * kv;
          d2 += q2[d] * kv;
          d3 += q3[d] * kv;
        }
#endif
        const float sum_relu = (d0 > 0.0f ? d0 : 0.0f) + (d1 > 0.0f ? d1 : 0.0f) +
                               (d2 > 0.0f ? d2 : 0.0f) + (d3 > 0.0f ? d3 : 0.0f);
        out_scores[g] = sum_relu * kInvSqrt128;
      }
    };

    if (complete >= 512 && pool4.started && pool4.num_threads > 1) {
      pool4.run([&](int tid, int nt) {
        score_range((complete * tid) / nt, (complete * (tid + 1)) / nt);
      });
    } else {
      score_range(0, complete);
    }
  }

  bool run_qsa_select_cpu_groups(int s, const float* query_4x128, int count,
                                 int* out_groups, int* out_n_grp, int max_groups_out) {
    const int complete = count / kQsaGroup;
    if (complete < 0 || complete > qsa_max_groups ||
        size_t(complete) * 128 > qsa_compressed[s].size()) {
      return false;
    }
    const int n_top = std::min(max_groups_out, complete);
    *out_n_grp = n_top;
    if (n_top <= 0) return true;
    if (complete <= n_top) {
      for (int g = 0; g < n_top; ++g) out_groups[g] = g;
      return true;
    }
    if (qsa_compressed_bf16[s].size() < size_t(complete) * 128) {
      sync_qsa_compressed_bf16(s, 0, size_t(complete));
    }
    if (qsa_cpu_scores.size() < size_t(complete)) qsa_cpu_scores.resize(size_t(complete));
    if (qsa_cpu_order.size() < size_t(complete)) qsa_cpu_order.resize(size_t(complete));
    float* scores = qsa_cpu_scores.data();
    cpu_qsa_compute_scores(query_4x128, qsa_compressed_bf16[s].data(), complete, scores);
    int* order = qsa_cpu_order.data();
    for (int g = 0; g < complete; ++g) order[g] = g;
    std::nth_element(order, order + n_top, order + complete, [scores](int a, int b) {
      if (scores[a] != scores[b]) return scores[a] > scores[b];
      return a < b;
    });
    std::memcpy(out_groups, order, size_t(n_top) * sizeof(int));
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
    if (!launch(net, ins, &out0) || plan_.sync(dev) != BM_SUCCESS) return false;
    return read_cached(qsa_sel_idx_dev, qsa_sel_idx_vaddr, out_indices, kQsaSelectOut * 4);
  }

  // Prepare ping-pong bank `bk` for batched qsa_group_{s} (Stage 1, N=256).
  // BF16 I/O mode: straight memcpy of BF16 hidden (half bandwidth, 0 conversion) + f32->bf16 cos/sin.
  // Legacy FP32 mode: multi-core NEON BF16->FP32 conversion.
  void prep_qsa_group_bank(int bk, const uint16_t* mixed_bf16, const float* cos_f32, const float* sin_f32,
                           int max_threads = 0) {
    const int N = qsa_group_batch_len;
    const size_t n_elems = size_t(N) * kHidden;
    if (qsa_group_is_bf16) {
      std::memcpy(pf_qsa_h_vaddr[bk], mixed_bf16, n_elems * 2u);
      if (qsa_group_cs_is_bf16) {
        uint16_t* cp = static_cast<uint16_t*>(pf_qsa_cos_vaddr[bk]);
        uint16_t* sp = static_cast<uint16_t*>(pf_qsa_sin_vaddr[bk]);
        const size_t cs_n = size_t(N) * kRopeDim;
        for (size_t i = 0; i < cs_n; ++i) {
          cp[i] = f32_to_bf16(cos_f32[i]);
          sp[i] = f32_to_bf16(sin_f32[i]);
        }
      } else {
        std::memcpy(pf_qsa_cos_vaddr[bk], cos_f32, size_t(N) * kRopeDim * 4u);
        std::memcpy(pf_qsa_sin_vaddr[bk], sin_f32, size_t(N) * kRopeDim * 4u);
      }
      cpu_dsb_sy();
      return;
    }
    float* hp = static_cast<float*>(pf_qsa_h_vaddr[bk]);
    auto cvt_range = [&](size_t lo, size_t hi) {
#if defined(__aarch64__)
      size_t i = lo;
      for (; i + 8 <= hi; i += 8) {
        uint16x8_t b8 = vld1q_u16(mixed_bf16 + i);
        vst1q_f32(hp + i, vreinterpretq_f32_u32(vshll_n_u16(vget_low_u16(b8), 16)));
        vst1q_f32(hp + i + 4, vreinterpretq_f32_u32(vshll_n_u16(vget_high_u16(b8), 16)));
      }
      for (; i < hi; ++i) hp[i] = bf16_to_f32(mixed_bf16[i]);
#else
      for (size_t i = lo; i < hi; ++i) hp[i] = bf16_to_f32(mixed_bf16[i]);
#endif
    };
    if (n_elems >= 65536 && pool4.started && pool4.num_threads > 1) {
      const int nt_use = (max_threads > 0) ? std::min(max_threads, pool4.num_threads) : pool4.num_threads;
      pool4.run_n(nt_use, [&](int tid, int nt) {
        const size_t lo = ((n_elems * size_t(tid)) / size_t(nt)) & ~size_t(7);
        const size_t hi = (tid + 1 == nt)
                              ? n_elems
                              : (((n_elems * size_t(tid + 1)) / size_t(nt)) & ~size_t(7));
        cvt_range(lo, hi);
      });
    } else {
      cvt_range(0, n_elems);
    }
    std::memcpy(pf_qsa_cos_vaddr[bk], cos_f32, size_t(N) * kRopeDim * 4);
    std::memcpy(pf_qsa_sin_vaddr[bk], sin_f32, size_t(N) * kRopeDim * 4);
    cpu_dsb_sy();
  }

  bool launch_qsa_group_batch(int s, int bk, bm_device_mem_t hidden, bm_device_mem_t keys) {
    const auto* net = qsa_group_net[s];
    const auto& st = net->stages[1];
    const size_t elem_b = qsa_group_is_bf16 ? 2u : 4u;
    const size_t cs_elem_b = qsa_group_cs_is_bf16 ? 2u : 4u;
    const size_t N = size_t(qsa_group_batch_len);
    const size_t G = N / size_t(kQsaGroup);
    bm_tensor_t ins[3] = {
        make_t(view_mem(hidden, 0, N * kHidden * elem_b), net->input_dtypes[0], st.input_shapes[0]),
        make_t(view_mem(pf_qsa_cos_buf[bk], 0, N * kRopeDim * cs_elem_b), net->input_dtypes[1], st.input_shapes[1]),
        make_t(view_mem(pf_qsa_sin_buf[bk], 0, N * kRopeDim * cs_elem_b), net->input_dtypes[2], st.input_shapes[2]),
    };
    bm_tensor_t outs[2] = {
        make_t(view_mem(pf_qsa_q_buf, 0, N * 4u * 128u * elem_b), net->output_dtypes[0], st.output_shapes[0]),
        make_t(view_mem(keys, 0, G * 128u * elem_b), net->output_dtypes[1], st.output_shapes[1]),
    };
    return launch(net, ins, outs);
  }

  bool launch_qsa_group_bank(int s, int bk) {
    return launch_qsa_group_batch(s, bk, pf_qsa_h_buf[bk], pf_qsa_k_buf[bk]);
  }

  // The first QSA block follows a dense 2048-token prefix. Without a snapshot
  // restore the BF16 mixed states are already contiguous on device. Compress
  // straight into the per-slot key archive, reusing the same RoPE across layers.
  bool prepare_ion_qsa_history() {
    const int rows = (length / kQsaGroup) * kQsaGroup;
    if (qsa_groups_done >= rows / kQsaGroup) return true;
    if (!has_batched_qsa || !use_cpu_rope || !qsa_group_is_bf16 || qsa_group_cs_is_bf16 ||
        qsa_group_batch_len <= 0 || rows != kQsaBudget || rows % qsa_group_batch_len != 0 ||
        rows > max_stage_win || ion_qsa_keys_cap < rows / kQsaGroup ||
        hist_base != 0 || host_hist_synced != 0 || qsa_groups_done != 0) {
      return ensure_host_hist_synced() && ensure_qsa_compressed_upto(length);
    }
    if (cos_hist.size() < size_t(rows) * kRopeDim || sin_hist.size() < size_t(rows) * kRopeDim) {
      return false;
    }
    const size_t cs_bytes = size_t(qsa_group_batch_len) * kRopeDim * sizeof(float);
    const size_t h_bytes = size_t(qsa_group_batch_len) * kHidden * 2;
    const size_t k_bytes = size_t(qsa_group_batch_len / kQsaGroup) * 128 * 2;
    for (int off = 0; off < rows; off += qsa_group_batch_len) {
      std::memcpy(pf_qsa_cos_vaddr[0], cos_hist.data() + size_t(off) * kRopeDim, cs_bytes);
      std::memcpy(pf_qsa_sin_vaddr[0], sin_hist.data() + size_t(off) * kRopeDim, cs_bytes);
      cpu_dsb_sy();
      for (int s = 0; s < kNumStages; ++s) {
        auto hidden = view_mem(dev_mixed_hist[s], size_t(off) * kHidden * 2, h_bytes);
        auto keys = view_mem(ion_qsa_keys[s], size_t(off / kQsaGroup) * 128 * 2, k_bytes);
        if (!launch_qsa_group_batch(s, 0, hidden, keys)) return false;
      }
      // Ten ordered launches share the discarded query scratch and fit the 16-entry FIFO.
      if (!sync_dev()) return false;
    }
    qsa_groups_done = ion_qsa_keys_synced = rows / kQsaGroup;
    hist_base = host_hist_synced = rows;
    cos_hist.erase(cos_hist.begin(), cos_hist.begin() + size_t(rows) * kRopeDim);
    sin_hist.erase(sin_hist.begin(), sin_hist.begin() + size_t(rows) * kRopeDim);
    // Only the incomplete group (up to three rows) can still need host staging.
    return ensure_host_hist_synced();
  }

  // Run 2-stage batched qsa_group_{s} (Stage 1: N=256 tokens -> 256x4x128 queries on device + 64x128 keys)
  bool run_qsa_group_batch(int s, const uint16_t* mixed_bf16, const float* cos_f32, const float* sin_f32,
                           float* out_comp_keys) {
    if (!has_batched_qsa || qsa_group_batch_len <= 0) return false;
    const int G = qsa_group_batch_len / kQsaGroup;
    prep_qsa_group_bank(0, mixed_bf16, cos_f32, sin_f32);
    if (!launch_qsa_group_bank(s, 0) || plan_.sync(dev) != BM_SUCCESS) return false;
    if (out_comp_keys) {
      if (qsa_group_is_bf16) {
        std::vector<uint16_t> tmp_k(size_t(G) * 128u);
        if (!read_cached(pf_qsa_k_buf[0], pf_qsa_k_vaddr[0], tmp_k.data(), tmp_k.size() * 2u)) return false;
        for (size_t i = 0; i < tmp_k.size(); ++i) out_comp_keys[i] = bf16_to_f32(tmp_k[i]);
      } else {
        if (!read_cached(pf_qsa_k_buf[0], pf_qsa_k_vaddr[0], out_comp_keys, size_t(G) * 128 * 4)) return false;
      }
    }
    return true;
  }

  bool ensure_qsa_compressed_upto(int cur_len) {
    const int target_groups = cur_len / kQsaGroup;
    if (qsa_groups_done >= target_groups) return true;
    if (target_groups > qsa_max_groups) return false;
    for (int s = 0; s < kNumStages; ++s) {
      ensure_qsa_compressed_rows(s, size_t(target_groups));
    }
    int g = qsa_groups_done;
    const int batch_g = has_batched_qsa ? (qsa_group_batch_len / kQsaGroup) : 0;
    if (batch_g > 0) {
      while (g + batch_g <= target_groups) {
        const int local_t0 = g * kQsaGroup - hist_base;
        if (local_t0 < 0 || size_t(local_t0 + qsa_group_batch_len) * kRopeDim > cos_hist.size()) return false;
        const float* cb = cos_hist.data() + size_t(local_t0) * kRopeDim;
        const float* sb = sin_hist.data() + size_t(local_t0) * kRopeDim;
        for (int s = 0; s < kNumStages; ++s) {
          if (size_t(local_t0 + qsa_group_batch_len) * kHidden > mixed_hist[s].size()) return false;
          const uint16_t* src = mixed_hist[s].data() + size_t(local_t0) * kHidden;
          if (!run_qsa_group_batch(s, src, cb, sb, qsa_compressed[s].data() + size_t(g) * 128)) {
            return false;
          }
        }
        g += batch_g;
      }
    }
    std::vector<float> h4(4 * kHidden);
    for (; g < target_groups; ++g) {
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
    const int old_done = qsa_groups_done;
    for (int s = 0; s < kNumStages; ++s) {
      sync_qsa_compressed_bf16(s, size_t(old_done), size_t(target_groups - old_done));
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
    if (ion_kv_active && ion_qsa_keys_cap >= target_groups) {
      if (!ensure_ion_qsa_keys_synced()) return false;
    }
    return true;
  }

  // Fast single-token text decode path (count == 1, patch < 0, length < 2051):
  // - Tier 1+2+3 (51-net CPU-PLE): CPU PLE+Embed+RoPE -> WC mmap + dsb sy -> 1-Burst 11 launches -> Cached invalidate argmax!
  // - Legacy 61-net quad4: 2-Burst 18 launches
  // - Legacy 73-net head16: full fallback
  bool decode_one_fast(int32_t tok, int* out_next, float* out_logits) {
    if (qsa_slot_any_valid) invalidate_qsa_slot_cache();
    const int pos = length;
    const int st_idx = pick_stage_idx(0, pos);
    const int win = stage_wins[0][st_idx];

    const uint16_t bf_zero = f32_to_bf16(0.0f);
    const uint16_t bf_neg = f32_to_bf16(-10000.0f);
    uint16_t h_mask_stack[kMaskStrideElems];
    const size_t mask_elems = use_shift_stage ? size_t(win) : size_t(win + 1);
    if (use_shift_stage) {
      // O9 Zero-Concat: Head/ShiftStage_{s-1} wrote k_new/v_new directly into hk_buf[s][pos]/hv_buf[s][pos].
      for (int i = 0; i <= pos; ++i) h_mask_stack[i] = bf_zero;
      for (int i = pos + 1; i < win; ++i) h_mask_stack[i] = bf_neg;
    } else {
      for (int i = 0; i < pos; ++i) h_mask_stack[i] = bf_zero;
      for (int i = pos; i < win; ++i) h_mask_stack[i] = bf_neg;
      h_mask_stack[win] = bf_zero;
    }

    if (use_cpu_ple && use_cpu_embed && use_cpu_rope) {
      if (position < 0 || position >= capacity) return false;
      if (tok < 0 || tok >= kVocab) return false;
      FgBusyGuard fg_guard(this);
      const double t0 = profile ? now_us() : 0.0;

      // 1) CPU PLE + Embed + CPU 1D M-RoPE into L1-hot stack buffers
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
      const double t_ple0 = now_us();
      if (!lookup_ple_token(tok, prev_t, older_t, h_ple, /*check_spec_rescue=*/true)) return false;
      ple_stats.last_decode_ple_us = now_us() - t_ple0;
      ple_stats.decode_steps += 1;

      uint16_t h_emb[kHidden];
      embed.lookup_bf16(tok, h_emb);

      float h_cos_f32[kRopeDim], h_sin_f32[kRopeDim];
      uint16_t h_cos_bf[kRopeDim], h_sin_bf[kRopeDim];
      position = mrope.step(position, -1, h_cos_f32, h_sin_f32, h_cos_bf, h_sin_bf);

      const double t1 = profile ? now_us() : 0.0;

      // 2) Zero-copy sequential WC mmap writes + incremental 1-write mask update + single dsb sy
      tile4_row_bf16(static_cast<uint16_t*>(res0_vaddr), h_emb);
      std::memcpy(dec_ple_vaddr, h_ple, kHidden * 2);
      std::memcpy(dec_cos_vaddr, h_cos_bf, kRopeDim * 2);
      std::memcpy(dec_sin_vaddr, h_sin_bf, kRopeDim * 2);
      if (use_shift_stage && dec_mask_cached_slot == active_slot_id &&
          dec_mask_cached_win == win && dec_mask_cached_pos + 1 == pos && pos < win) {
        static_cast<uint16_t*>(dec_mask_vaddr)[pos] = bf_zero;
        dec_mask_cached_pos = pos;
      } else {
        std::memcpy(dec_mask_vaddr, h_mask_stack, mask_elems * 2);
        if (use_shift_stage) {
          dec_mask_cached_slot = active_slot_id;
          dec_mask_cached_win = win;
          dec_mask_cached_pos = pos;
        }
      }
      cpu_dsb_sy();

      const double t2 = profile ? now_us() : 0.0;

      // 3) Single-Burst TPU launches (<= 16-slot hwq) + ONE bm_thread_sync!
      const int cb_in = conv_bank;
      const int cb_out = 1 - conv_bank;
      const int pb_in = ple_bank;
      const int pb_out = 1 - ple_bank;
      if (use_shift_stage) {
        // O6+O9: 12-launch single-burst (shift_head + shift_stage_0..8 + shift_tail + lm_head)
        const size_t kv_off = size_t(pos) * kKvRowBytes;
        const size_t mx_off = size_t(pos) * kHidden * 2u;
        bm_device_mem_t msk_view = view_mem(dec_mask_bf16, 0, size_t(win) * 2u);
        if (!launch_shift_head(res_buf[0], res_buf[1], shift_qg_buf[0], shift_ainj_buf[0],
                               view_mem(hk_buf[0], kv_off, kKvRowBytes),
                               view_mem(hv_buf[0], kv_off, kKvRowBytes),
                               view_mem(dev_mixed_hist[0], mx_off, kHidden * 2u),
                               dec_cos_bf16, dec_sin_bf16, dec_ple_bf16,
                               cb_in, cb_out, pb_in, pb_out)) {
          return false;
        }
        for (int s = 0; s < kNumStages - 1; ++s) {
          if (!launch_shift_stage(s, st_idx,
                                  res_buf[(s + 1) & 1], res_buf[s & 1],
                                  shift_qg_buf[s & 1], shift_ainj_buf[s & 1],
                                  shift_qg_buf[(s + 1) & 1], shift_ainj_buf[(s + 1) & 1],
                                  view_mem(hk_buf[s + 1], kv_off, kKvRowBytes),
                                  view_mem(hv_buf[s + 1], kv_off, kKvRowBytes),
                                  view_mem(dev_mixed_hist[s + 1], mx_off, kHidden * 2u),
                                  dec_cos_bf16, dec_sin_bf16, msk_view,
                                  cb_in, cb_out)) {
            return false;
          }
        }
        if (!launch_shift_tail(st_idx, res_buf[0], res_buf[1],
                               shift_qg_buf[1], shift_ainj_buf[1], msk_view)) {
          return false;
        }
        if (!launch_lm_head(res_buf[1])) return false;
      } else {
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
      }

      // Hide host bookkeeping (history vectors + transition stats + speculative PLE) behind the ~25 ms TPU burst!
      cos_hist.insert(cos_hist.end(), h_cos_f32, h_cos_f32 + kRopeDim);
      sin_hist.insert(sin_hist.end(), h_sin_f32, h_sin_f32 + kRopeDim);
      if (tok != eos_id) {
        session_trans.record(older_t == eos_id ? -1 : older_t, prev_t == eos_id ? -1 : prev_t, tok);
      }
      kick_speculative_prefetch(ple_prev[0], ple_prev[1]);

      bm_status_t sync_rc = plan_.sync(dev);
      spec_cancel.store(true, std::memory_order_release);
      if (sync_rc != BM_SUCCESS) {
        hw_fault = true;
        failed = true;
        return false;
      }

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
        if (s == 1 && plan_.sync(dev) != BM_SUCCESS) return false;
      }
      if (!launch_lm_head(res_buf[kNumStages & 1])) return false;
      if (plan_.sync(dev) != BM_SUCCESS) return false;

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

    if (!launch_text_pos(static_cast<float>(position), -1.0f) || plan_.sync(dev) != BM_SUCCESS) return false;
    {
      const auto& st = embed_net->stages[0];
      bm_tensor_t in0 = make_t(tok_ids_dev, embed_net->input_dtypes[0], st.input_shapes[0]);
      bm_tensor_t out0 = make_t(embed_out_dev, embed_net->output_dtypes[0], st.output_shapes[0]);
      if (!launch(embed_net, &in0, &out0) || plan_.sync(dev) != BM_SUCCESS) return false;
    }
    {
      const auto& st = ple_ids_net->stages[0];
      bm_tensor_t in0 = make_t(ple_win_dev, ple_ids_net->input_dtypes[0], st.input_shapes[0]);
      bm_tensor_t out0 = make_t(ple_ids_out_dev, ple_ids_net->output_dtypes[0], st.output_shapes[0]);
      if (!launch(ple_ids_net, &in0, &out0) || plan_.sync(dev) != BM_SUCCESS) return false;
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
    if (plan_.sync(dev) != BM_SUCCESS) return false;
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
      if (s == 4 && plan_.sync(dev) != BM_SUCCESS) return false;
    }
    if (!launch_lm_head(res_buf[kNumStages & 1])) return false;
    if (plan_.sync(dev) != BM_SUCCESS) return false;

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

  int pick_pf_len_stage(int target_L) const {
    for (size_t i = 0; i < pf_lens.size(); ++i) {
      if (pf_lens[i] == target_L) return static_cast<int>(i);
    }
    return -1;
  }

  int pick_pf_tail_len(int min_L) const {
    int best = -1;
    for (int L : pf_lens) {
      if (L >= min_L && (best < 0 || L < best)) best = L;
    }
    return best;
  }

  int pick_pf_fa_stage(int L, int need_mk) const {
    int best = -1;
    int best_mq = 0;
    int best_mk = INT_MAX;
    for (size_t i = 0; i < pf_fa_configs.size(); ++i) {
      const int mq = pf_fa_configs[i].first;
      const int mk = pf_fa_configs[i].second;
      if (mq > 0 && mq <= L && (L % mq) == 0 && mk >= need_mk) {
        if (mq > best_mq || (mq == best_mq && mk < best_mk)) {
          best_mq = mq;
          best_mk = mk;
          best = static_cast<int>(i);
        }
      }
    }
    return best;
  }

  int pick_pf_fa_exact_mq(int target_mq, int need_mk) const {
    int best = -1;
    int best_mk = INT_MAX;
    for (size_t i = 0; i < pf_fa_configs.size(); ++i) {
      const int mq = pf_fa_configs[i].first;
      const int mk = pf_fa_configs[i].second;
      if (mq == target_mq && mk >= need_mk && mk < best_mk) {
        best_mk = mk;
        best = static_cast<int>(i);
      }
    }
    return best;
  }

  // Pick next causal FA slice for `rem` remaining valid rows within `avail_pad` padded capacity.
  // Prefers a single padded slice (smallest mq >= rem, mq <= avail_pad); otherwise largest mq <= rem.
  int pick_pf_fa_slice(int rem, int avail_pad, int need_mk) const {
    int best_pad = -1;
    int best_pad_mq = INT_MAX;
    int best_pad_mk = INT_MAX;
    int best_sub = -1;
    int best_sub_mq = 0;
    int best_sub_mk = INT_MAX;
    for (size_t i = 0; i < pf_fa_configs.size(); ++i) {
      const int mq = pf_fa_configs[i].first;
      const int mk = pf_fa_configs[i].second;
      if (mq <= 0 || mq > avail_pad || mk < need_mk) continue;
      if (mq >= rem) {
        if (mq < best_pad_mq || (mq == best_pad_mq && mk < best_pad_mk)) {
          best_pad_mq = mq;
          best_pad_mk = mk;
          best_pad = static_cast<int>(i);
        }
      } else {
        if (mq > best_sub_mq || (mq == best_sub_mq && mk < best_sub_mk)) {
          best_sub_mq = mq;
          best_sub_mk = mk;
          best_sub = static_cast<int>(i);
        }
      }
    }
    return (best_pad >= 0) ? best_pad : best_sub;
  }

  bool can_tile_causal_fa(int valid_L, int pad_L, int total_kv) const {
    int off = 0;
    while (off < valid_L) {
      const int st = pick_pf_fa_slice(valid_L - off, pad_L - off, total_kv);
      if (st < 0) return false;
      const int mq = pf_fa_configs[size_t(st)].first;
      off += std::min(mq, valid_L - off);
    }
    return true;
  }

  struct MoeBin {
    int stage_idx = 0;
    int B = 0;
    int valid_rows = 0;
    std::vector<int> row_tok;
    std::vector<int32_t> idx;
    std::vector<uint16_t> w_bf16;
  };

  int pick_pf_gdn_stage(int L) const {
    int best = -1;
    int best_g = 0;
    for (size_t i = 0; i < pf_gdn_lens.size(); ++i) {
      const int g = pf_gdn_lens[i];
      if (g > 0 && g <= L && (L % g) == 0 && g > best_g) {
        best_g = g;
        best = static_cast<int>(i);
      }
    }
    return best;
  }

  // Largest supported GDN stage <= rem (used by Guardrail A to strictly cover [0..valid_L)).
  int pick_pf_gdn_stage_le(int rem) const {
    int best = -1;
    int best_g = 0;
    for (size_t i = 0; i < pf_gdn_lens.size(); ++i) {
      const int g = pf_gdn_lens[i];
      if (g > 0 && g <= rem && g > best_g) {
        best_g = g;
        best = static_cast<int>(i);
      }
    }
    return best;
  }

  struct PfChunk {
    int valid_L = 0;
    int pad_L = 0;
  };

  static double pf_chunk_cost_ms(int valid_L, int pad_L, bool is_qsa) {
    // 40-layer CV84X6 cost model:
    //  - Active MoE experts follow coupon-collector occupancy 256*(1-(255/256)^(8*valid_L))
    //    (padding rows are skipped by Guardrail C, so MoE depends strictly on valid_L!)
    //  - Non-MoE pre/mid/hc_add scale linearly with pad_L (~0.52 ms/tok across 40 layers)
    //  - Per-chunk fixed orchestration + QSA overhead, plus tail-state fixup overhead when padded
    const double act_exp = 256.0 * (1.0 - std::pow(255.0 / 256.0, 8.0 * double(valid_L)));
    const double moe_ms = 4.3 * act_exp;
    const double fixed_ms = is_qsa ? 60.0 : 35.0;
    const double non_moe_ms = 0.52 * double(pad_L);
    const double pad_ov_ms = (pad_L > valid_L) ? 45.0 : 0.0;
    return moe_ms + fixed_ms + non_moe_ms + pad_ov_ms;
  }

  // Guardrail D: Optimal chunk planner supporting static L=1024 and Pad Single-Chunk + MoE Skip-Padding.
  // Env toggles (read dynamically for clean A/B ablation):
  //   CV_Q4F_PF_PAD_SINGLE=1|0  (default 1: enable optimal Pad Single-Chunk)
  //   CV_Q4F_PF_SKIP_1024=0|1   (default 0: set 1 to hide L=1024 stage for legacy baseline A/B)
  std::vector<PfChunk> plan_pf_chunks(int total_count, int start_pos, int chunk_limit, bool is_qsa) const {
    std::vector<PfChunk> plan;
    if (pf_lens.empty() || total_count < pf_lens.front()) return plan;

    const char* pad_env = std::getenv("CV_Q4F_PF_PAD_SINGLE");
    const bool pad_req = !(pad_env && std::strcmp(pad_env, "0") == 0);
    const char* skip1024_env = std::getenv("CV_Q4F_PF_SKIP_1024");
    const bool skip_1024 = (skip1024_env && std::strcmp(skip1024_env, "1") == 0);

    std::vector<int> avail;
    avail.reserve(pf_lens.size());
    for (int L : pf_lens) {
      if (L > chunk_limit) continue;
      if (skip_1024 && L == 1024) continue;
      avail.push_back(L);
    }
    if (avail.empty()) return plan;

    const int min_L = avail.front();
    const int max_L = avail.back();
    const int tail_lin_L = pick_pf_tail_len(4);
    const int tail_ple_L = pick_pf_tail_len(16);
    const bool can_pad = pad_req && use_decoupled_pf &&
                         tail_lin_L > 0 && tail_ple_L > 0 &&
                         (is_qsa || (has_split_fa && pf_k_tmp_buf.size > 0));

    auto chunk_feasible = [&](int cur_pos, int valid_L, int pad_L) -> bool {
      if (is_qsa) {
        return (valid_L % kQsaGroup) == 0 && (pad_L % kQsaGroup) == 0;
      }
      if (cur_pos > 0 && !has_split_fa) return false;
      if (!use_decoupled_pf && cur_pos == 0) return (valid_L == pad_L);
      if (cur_pos + valid_L > max_stage_win) return false;
      return can_tile_causal_fa(valid_L, pad_L, cur_pos + valid_L);
    };

    // 1) Peel full max_L exact chunks first (always optimal; 0 padding waste)
    int cur_pos = start_pos;
    int rem = total_count;
    while (rem >= max_L && chunk_feasible(cur_pos, max_L, max_L)) {
      plan.push_back(PfChunk{max_L, max_L});
      cur_pos += max_L;
      rem -= max_L;
    }

    // 2) Legacy greedy path when Pad Single-Chunk is disabled or unavailable
    if (!can_pad) {
      while (rem >= min_L) {
        int chosen = 0;
        for (auto it = avail.rbegin(); it != avail.rend(); ++it) {
          if (*it <= rem && chunk_feasible(cur_pos, *it, *it)) {
            chosen = *it;
            break;
          }
        }
        if (chosen == 0) break;
        plan.push_back(PfChunk{chosen, chosen});
        cur_pos += chosen;
        rem -= chosen;
      }
      return plan;
    }

    // 3) Optimal 1D DP over the remaining aligned prefix [0 .. aligned] (< max_L)
    const int aligned = (rem / min_L) * min_L;
    if (aligned < min_L) return plan;

    const int n_states = aligned / min_L;
    constexpr double kInf = 1e18;
    constexpr double kPadMarginMs = 60.0;
    std::vector<double> dp(size_t(n_states + 1), kInf);
    std::vector<PfChunk> choice(size_t(n_states + 1), PfChunk{0, 0});
    dp[0] = 0.0;

    for (int s = 1; s <= n_states; ++s) {
      const int r = s * min_L;
      const int pos_for_r = cur_pos + (aligned - r);
      // Option A: exact chunk L <= r followed by optimal plan for (r - L).
      // Iterate avail in descending order so equal-cost decompositions emit larger chunks first (e.g. 1024 + 4).
      for (auto it = avail.rbegin(); it != avail.rend(); ++it) {
        const int L = *it;
        if (L > r || (L % min_L) != 0) continue;
        const int prev_s = s - (L / min_L);
        if (dp[size_t(prev_s)] >= kInf * 0.5) continue;
        if (!chunk_feasible(pos_for_r, L, L)) continue;
        const double cost = pf_chunk_cost_ms(L, L, is_qsa) + dp[size_t(prev_s)];
        if (cost < dp[size_t(s)]) {
          dp[size_t(s)] = cost;
          choice[size_t(s)] = PfChunk{L, L};
        }
      }
      // Option B: finish all r remaining tokens in ONE single padded chunk (smallest pad_L > r)
      if (r >= tail_ple_L) {
        int pad_L = 0;
        for (int L : avail) {
          if (L > r) {
            pad_L = L;
            break;
          }
        }
        if (pad_L > r && chunk_feasible(pos_for_r, r, pad_L)) {
          const double cost = pf_chunk_cost_ms(r, pad_L, is_qsa) + kPadMarginMs;
          if (cost < dp[size_t(s)]) {
            dp[size_t(s)] = cost;
            choice[size_t(s)] = PfChunk{r, pad_L};
          }
        }
      }
    }

    if (dp[size_t(n_states)] >= kInf * 0.5) {
      // Fallback to greedy if any constraint prevented covering full `aligned`
      while (rem >= min_L) {
        int chosen = 0;
        for (auto it = avail.rbegin(); it != avail.rend(); ++it) {
          if (*it <= rem && chunk_feasible(cur_pos, *it, *it)) {
            chosen = *it;
            break;
          }
        }
        if (chosen == 0) break;
        plan.push_back(PfChunk{chosen, chosen});
        cur_pos += chosen;
        rem -= chosen;
      }
      return plan;
    }

    int s = n_states;
    while (s > 0) {
      const PfChunk c = choice[size_t(s)];
      if (c.valid_L <= 0) break;
      plan.push_back(c);
      s -= c.valid_L / min_L;
    }
    return plan;
  }

  int pick_pf_moe_stage(int rows) const {
    int best = -1;
    int best_b = INT_MAX;
    for (size_t i = 0; i < pf_moe_lens.size(); ++i) {
      const int b = pf_moe_lens[i];
      if (b >= rows && b < best_b) {
        best_b = b;
        best = static_cast<int>(i);
      }
    }
    return best;
  }

  // Load-balanced slot-level Cap-16 MoE bin packer:
  // Guarantees count(expert e in bin) <= cap (default 16) for every expert e in [0..255] and every bin,
  // avoiding FW_BMNET_MLP's count_per_expert > 16 M-tile bug with 0 approximation and minimal overflow bins.
  std::vector<MoeBin> pack_moe_cap16_bins(int L, const int32_t* idx_all, const uint16_t* w_all) const {
    constexpr int kNumExp = 256;
    constexpr int kTopK = 8;
    const int cap = std::max(1, pf_moe_expert_cap);
    // Cap main bins at B=64 (when supported): on skewed MoE routing (e.g. Qwen4 top-8 hot experts
    // hit by 50%+ of tokens), 32x B=64 bins absorb 4x more hot-expert slots in Phase 1 than 8x B=256
    // (512 vs 128 per expert), slashing Phase-2 overflow bins and cutting 2K Prefill by >1.1s.
    const int b_max = (pf_moe_lens.size() >= 2 && pick_pf_moe_stage(64) >= 0) ? 64 : pf_moe_max_len;
    const uint16_t bf_zero = f32_to_bf16(0.0f);

    const int n_main = std::max(1, (L + b_max - 1) / b_max);
    struct MainBinState {
      int rows = 0;
      int cap_rows = 0;
      int cnt[kNumExp]{};
      std::vector<int> row_tok;
      std::vector<int32_t> idx;
      std::vector<uint16_t> w_bf16;
    };
    std::vector<MainBinState> mains(static_cast<size_t>(n_main));
    const int base_cap = (L + n_main - 1) / n_main;
    for (int b = 0; b < n_main; ++b) {
      mains[size_t(b)].cap_rows = std::min(b_max, base_cap);
      mains[size_t(b)].row_tok.reserve(size_t(mains[size_t(b)].cap_rows));
      mains[size_t(b)].idx.reserve(size_t(mains[size_t(b)].cap_rows) * kTopK);
      mains[size_t(b)].w_bf16.reserve(size_t(mains[size_t(b)].cap_rows) * kTopK);
    }

    struct OverflowPair {
      int32_t exp;
      uint16_t w_bf16;
    };
    std::vector<std::vector<OverflowPair>> overflow(static_cast<size_t>(L));
    int overflow_total = 0;

    // 1) Load-balanced placement into n_main bins (minimizing overflows per token)
    for (int t = 0; t < L; ++t) {
      const int32_t* tidx = idx_all + size_t(t) * kTopK;
      const uint16_t* tw = w_all + size_t(t) * kTopK;
      int best_b = 0;
      int best_score = INT_MAX;
      for (int b = 0; b < n_main; ++b) {
        if (mains[size_t(b)].rows >= mains[size_t(b)].cap_rows) continue;
        int ov = 0;
        int hits = 0;
        for (int k = 0; k < kTopK; ++k) {
          const int e = tidx[k] & 255;
          if (mains[size_t(b)].cnt[e] >= cap) {
            ++ov;
          } else if (mains[size_t(b)].cnt[e] > 0) {
            ++hits;
          }
        }
        const int score = ov * 16384 - hits * 256 + mains[size_t(b)].rows;
        if (score < best_score) {
          best_score = score;
          best_b = b;
        }
      }
      auto& mb = mains[size_t(best_b)];
      mb.row_tok.push_back(t);
      mb.rows += 1;
      for (int k = 0; k < kTopK; ++k) {
        const int32_t e = tidx[k] & 255;
        if (mb.cnt[e] < cap) {
          mb.idx.push_back(e);
          mb.w_bf16.push_back(tw[k]);
          mb.cnt[e] += 1;
        } else {
          mb.idx.push_back(-1);
          mb.w_bf16.push_back(bf_zero);
          overflow[size_t(t)].push_back(OverflowPair{e, tw[k]});
          ++overflow_total;
        }
      }
    }

    auto pick_dummy_expert = [cap](int cnt[kNumExp], int& cursor) -> int32_t {
      // Prefer an already-active expert (1 <= cnt < cap) to avoid activating cold experts
      for (int step = 0; step < kNumExp; ++step) {
        const int e = (cursor + step) & 255;
        if (cnt[e] > 0 && cnt[e] < cap) {
          cursor = e;
          cnt[e] += 1;
          return e;
        }
      }
      for (int step = 0; step < kNumExp; ++step) {
        const int e = (cursor + step) & 255;
        if (cnt[e] < cap) {
          cursor = e;
          cnt[e] += 1;
          return e;
        }
      }
      return 0;
    };

    std::vector<MoeBin> bins;
    bins.reserve(static_cast<size_t>(n_main + 4));

    // Finalize main bins (pad rows to valid moe_lens stage & fill -1 dummy slots with w=0)
    for (int b = 0; b < n_main; ++b) {
      auto& mb = mains[size_t(b)];
      if (mb.rows == 0) continue;
      const int mst = pick_pf_moe_stage(mb.rows);
      const int B = pf_moe_lens[size_t(mst)];
      MoeBin out;
      out.stage_idx = mst;
      out.B = B;
      out.valid_rows = mb.rows;
      out.row_tok = std::move(mb.row_tok);
      out.idx.resize(size_t(B) * kTopK);
      out.w_bf16.assign(size_t(B) * kTopK, bf_zero);
      int cursor = 0;
      for (int i = 0; i < mb.rows * kTopK; ++i) {
        if (mb.idx[size_t(i)] >= 0) {
          out.idx[size_t(i)] = mb.idx[size_t(i)];
          out.w_bf16[size_t(i)] = mb.w_bf16[size_t(i)];
        } else {
          out.idx[size_t(i)] = pick_dummy_expert(mb.cnt, cursor);
          out.w_bf16[size_t(i)] = bf_zero;
        }
      }
      for (int r = mb.rows; r < B; ++r) {
        for (int k = 0; k < kTopK; ++k) {
          out.idx[size_t(r) * kTopK + k] = pick_dummy_expert(mb.cnt, cursor);
        }
      }
      bins.push_back(std::move(out));
    }

    // 2) Pack remaining overflow pairs into compact residual bins (capped at <= 64 rows, and
    //    automatically dropping to B=16 when <= 2 hot experts remain to avoid wasting cold dummy slots).
    const int ov_max_rows = std::min(b_max, 64);
    std::vector<int> active_toks;
    if (overflow_total > 0) {
      active_toks.reserve(static_cast<size_t>(L));
      for (int t = 0; t < L; ++t) {
        if (!overflow[size_t(t)].empty()) active_toks.push_back(t);
      }
      std::stable_sort(active_toks.begin(), active_toks.end(), [&](int a, int b) {
        return overflow[size_t(a)].size() > overflow[size_t(b)].size();
      });
    }
    while (!active_toks.empty()) {
      int cnt[kNumExp]{};
      std::vector<int> row_tok;
      std::vector<int32_t> ridx;
      std::vector<uint16_t> rw;
      std::vector<int> next_active;
      next_active.reserve(active_toks.size());

      int exp_rem[kNumExp]{};
      int rem_unique = 0;
      for (int t : active_toks) {
        for (const auto& p : overflow[size_t(t)]) {
          if (exp_rem[p.exp]++ == 0) ++rem_unique;
        }
      }
      const int bin_row_lim = (rem_unique <= 2 && int(active_toks.size()) > 16) ? 16 : ov_max_rows;

      for (int t : active_toks) {
        auto& ov = overflow[size_t(t)];
        if (int(row_tok.size()) >= bin_row_lim) {
          next_active.push_back(t);
          continue;
        }
        int placed = 0;
        int32_t slots_e[kTopK];
        uint16_t slots_w[kTopK];
        std::vector<OverflowPair> rem_ov;
        for (const auto& p : ov) {
          if (placed < kTopK && cnt[p.exp] < cap) {
            slots_e[placed] = p.exp;
            slots_w[placed] = p.w_bf16;
            cnt[p.exp] += 1;
            ++placed;
          } else {
            rem_ov.push_back(p);
          }
        }
        if (placed > 0) {
          row_tok.push_back(t);
          for (int k = 0; k < placed; ++k) {
            ridx.push_back(slots_e[k]);
            rw.push_back(slots_w[k]);
          }
          for (int k = placed; k < kTopK; ++k) {
            ridx.push_back(-1);
            rw.push_back(bf_zero);
          }
          ov.swap(rem_ov);
        }
        if (!ov.empty()) next_active.push_back(t);
      }
      active_toks.swap(next_active);

      const int rows = static_cast<int>(row_tok.size());
      const int mst = pick_pf_moe_stage(rows);
      const int B = pf_moe_lens[size_t(mst)];
      MoeBin out;
      out.stage_idx = mst;
      out.B = B;
      out.valid_rows = rows;
      out.row_tok = std::move(row_tok);
      out.idx.resize(size_t(B) * kTopK);
      out.w_bf16.assign(size_t(B) * kTopK, bf_zero);
      int cursor = 0;
      for (int i = 0; i < rows * kTopK; ++i) {
        if (ridx[size_t(i)] >= 0) {
          out.idx[size_t(i)] = ridx[size_t(i)];
          out.w_bf16[size_t(i)] = rw[size_t(i)];
        } else {
          out.idx[size_t(i)] = pick_dummy_expert(cnt, cursor);
          out.w_bf16[size_t(i)] = bf_zero;
        }
      }
      for (int r = rows; r < B; ++r) {
        for (int k = 0; k < kTopK; ++k) {
          out.idx[size_t(r) * kTopK + k] = pick_dummy_expert(cnt, cursor);
        }
      }
      bins.push_back(std::move(out));
    }
    return bins;
  }

  static bool shape(const bm_shape_t& x, std::initializer_list<int> dims) {
    return x.num_dims == int(dims.size()) && std::equal(dims.begin(), dims.end(), x.dims);
  }

  // A sparse decode graph replaces just K/V with their archive views
  // and appends the 513 original indices. All other inputs and outputs
  // must match the native single-query graph, including recurrent state.
  bool valid_window(const bm_net_info_t* net, const bm_net_info_t* ref, int kv) const {
    if (!net || !ref || net->core_num != plan_.cores() || net->is_dynamic ||
        net->addr_mode != ADDR_MODE_IO_TAG || net->input_num != ref->input_num + 1 ||
        net->output_num != ref->output_num || net->input_num <= kv + 2 ||
        net->input_dtypes[ref->input_num] != BM_INT32 ||
        net->stage_num <= 0 || net->stage_num != int(qsa_kv_gather_arch_groups.size())) return false;
    auto same = [](const bm_shape_t& x, const bm_shape_t& y) {
      return x.num_dims == y.num_dims && std::equal(x.dims, x.dims + x.num_dims, y.dims);
    };
    const bm_stage_info_t* win = nullptr;
    for (int i = 0; i < ref->stage_num; ++i)
      if (shape(ref->stages[i].input_shapes[kv], {1, 2304, 2, 256})) win = &ref->stages[i];
    if (!win) return false;
    for (int j = 0; j < net->stage_num; ++j) {
      const auto& st = net->stages[j];
      if (!shape(st.input_shapes[ref->input_num], {kQsaTopGroups + 1})) return false;
      for (int i = 0; i < ref->input_num; ++i) {
        if (ref->input_dtypes[i] != net->input_dtypes[i]) return false;
        if (i == kv || i == kv + 1) {
          if (net->input_dtypes[i] != BM_BFLOAT16 ||
              !shape(st.input_shapes[i], {qsa_kv_gather_arch_groups[j], 2048})) return false;
        } else if (!same(win->input_shapes[i], st.input_shapes[i])) return false;
      }
      for (int i = 0; i < ref->output_num; ++i)
        if (ref->output_dtypes[i] != net->output_dtypes[i] ||
            !same(win->output_shapes[i], st.output_shapes[i])) return false;
    }
    return true;
  }

  bool launch_window(const bm_net_info_t* net, int groups, bm_device_mem_t k, bm_device_mem_t v,
                     bm_device_mem_t indices, int kv, bm_tensor_t* in, bm_tensor_t* out) {
    for (int i = 0; i < net->stage_num; ++i) {
      const auto* shapes = net->stages[i].input_shapes;
      if (shapes[kv].dims[0] != groups) continue;
      const size_t bytes = size_t(groups) * kQsaGroup * kKvRowBytes;
      in[kv] = make_t(view_mem(k, 0, bytes), BM_BFLOAT16, shapes[kv]);
      in[kv + 1] = make_t(view_mem(v, 0, bytes), BM_BFLOAT16, shapes[kv + 1]);
      in[net->input_num - 1] = make_t(view_mem(indices, 0, (kQsaTopGroups + 1) * sizeof(int32_t)),
                                     BM_INT32, shapes[net->input_num - 1]);
      return launch(net, in, out);
    }
    return false;
  }

  // Only the first three tokens of a group have no new archive key.
  // The fourth always follows the existing compression + score path.
  bool valid_query(const bm_net_info_t* net) const {
    if (!net || net->input_num != 4 || net->output_num != 1 || net->stage_num <= 0 ||
        net->is_dynamic || net->addr_mode != ADDR_MODE_IO_TAG || net->core_num != plan_.cores() ||
        net->input_dtypes[0] != BM_BFLOAT16 || net->input_dtypes[1] != BM_FLOAT32 ||
        net->input_dtypes[2] != BM_FLOAT32 || net->input_dtypes[3] != BM_BFLOAT16 ||
        net->output_dtypes[0] != BM_BFLOAT16) return false;
    int i = 0;
    for (const auto& conf : qsa_score_configs) {
      if (conf.first != 1) continue;
      if (i >= net->stage_num) return false;
      const auto& st = net->stages[i++];
      if (!shape(st.input_shapes[0], {1, kHidden}) || !shape(st.input_shapes[1], {1, kRopeDim}) ||
          !shape(st.input_shapes[2], {1, kRopeDim}) || !shape(st.input_shapes[3], {conf.second, 128}) ||
          !shape(st.output_shapes[0], {conf.second})) return false;
    }
    return i == net->stage_num;
  }

  bool query_score(int s, int gpad, bm_device_mem_t mixed, bm_device_mem_t cos, bm_device_mem_t sin,
                   bm_device_mem_t keys, bm_device_mem_t score) {
    const auto* n = qsa_query_net[s];
    for (int j = 0; j < n->stage_num; ++j) {
      const auto& st = n->stages[j];
      if (st.output_shapes[0].dims[0] != gpad) continue;
      bm_tensor_t inputs[4] = {
          make_t(mixed, BM_BFLOAT16, st.input_shapes[0]),
          make_t(view_mem(cos, 0, kRopeDim * sizeof(float)), BM_FLOAT32, st.input_shapes[1]),
          make_t(view_mem(sin, 0, kRopeDim * sizeof(float)), BM_FLOAT32, st.input_shapes[2]),
          make_t(view_mem(keys, 0, size_t(gpad) * 128 * 2), BM_BFLOAT16, st.input_shapes[3]),
      };
      auto output = make_t(view_mem(score, 0, size_t(gpad) * 2), BM_BFLOAT16, st.output_shapes[0]);
      return launch(n, inputs, &output);
    }
    return false;
  }

  // Never infer direct coefficient views from the network name alone.
  bool init_direct_mlp(int width, const bm_net_info_t* net) {
    if (!net || net->input_num != 1 + 2 * width || net->output_num != 1 ||
        net->stage_num <= 0 || net->is_dynamic || net->addr_mode != ADDR_MODE_IO_TAG ||
        net->input_dtypes[0] != BM_BFLOAT16 || net->output_dtypes[0] != BM_BFLOAT16)
      return false;
    auto& sizes = direct_sizes[width];
    for (int i = 0; i < net->stage_num; ++i) {
      const auto& st = net->stages[i];
      const auto& x = st.input_shapes[0];
      if (x.num_dims != 3) return false;
      const int m = x.dims[1];
      if (m <= 0 || m > 1024 / std::min(width, 4) || m % (4 / std::min(width, 4)) ||
          (!sizes.empty() && m <= sizes.back()) || !shape(x, {width, m, kHidden}) ||
          !shape(st.output_shapes[0], {width, m, kHidden})) return false;
      for (int j = 1; j < net->input_num; j += 2) {
        if (net->input_dtypes[j] != BM_UINT8 || net->input_dtypes[j+1] != BM_BFLOAT16 ||
            !shape(st.input_shapes[j], {517, 512, 1024}) ||
            !shape(st.input_shapes[j+1], {25281, 8192})) return false;
      }
      sizes.push_back(m);
    }
    direct_mlp[width] = net;
    return true;
  }

  int pick_pf_exp_stage(int rows) const {
    int best = -1;
    int best_m = INT_MAX;
    for (size_t i = 0; i < pf_exp_lens.size(); ++i) {
      const int m = pf_exp_lens[i];
      if (m >= rows && m < best_m) {
        best_m = m;
        best = static_cast<int>(i);
      }
    }
    return best;
  }

  int pick_pf_exp_2x_stage(int M) const {
    for (size_t i = 0; i < pf_exp_2x_lens.size(); ++i) {
      if (pf_exp_2x_lens[i] == M) return static_cast<int>(i);
    }
    return -1;
  }

  // Zero-copy static IO_TAG A16MatMul MoE Prefill (1x & 2x paired) reading unsplit mi=512
  // expert weights directly from qwen4_stage_s coeff_mem, with double-buffered wave overlap.
  // Guardrail C: skips padding rows [valid_L .. pad_L) entirely (zero router read, zero expert MLP, zero scatter/cvt).
  bool launch_pf_expert_mlp_moe(int lid, int pf_st, int pad_L, int valid_L,
                                bm_device_mem_t res_shared, bm_device_mem_t res_out) {
    const int L = pad_L;
    const int vL = std::min(valid_L, pad_L);
    const double t_p0 = profile ? now_us() : 0.0;
    if (plan_.sync(dev) != BM_SUCCESS) return false;
    const double t_p1 = profile ? now_us() : 0.0;
    if (profile) prof_moe_sync_mid_us += (t_p1 - t_p0);

    const size_t mm_pad_bytes = size_t(L) * kHidden * 2;
    const size_t mm_valid_bytes = size_t(vL) * kHidden * 2;
    const bool w_is_f32 = (pf_mid_net[lid]->output_dtypes[4] == BM_FLOAT32);
    const size_t tk_bytes = size_t(vL) * 8 * (w_is_f32 ? 4u : 2u);
    const bool idx_is_i32 = (pf_mid_net[lid]->output_dtypes[3] == BM_INT32);
    const bool idx_is_f32 = (pf_mid_net[lid]->output_dtypes[3] == BM_FLOAT32);
    const size_t idx_bytes = size_t(vL) * 8 * ((idx_is_i32 || idx_is_f32) ? 4u : 2u);
    if (bm_mem_invalidate_partial_device_mem(dev, &pf_tk_idx_buf, 0, static_cast<unsigned int>(idx_bytes)) != BM_SUCCESS ||
        bm_mem_invalidate_partial_device_mem(dev, &pf_tk_w_buf, 0, static_cast<unsigned int>(tk_bytes)) != BM_SUCCESS) {
      return false;
    }
    const double t_p2 = profile ? now_us() : 0.0;
    if (profile) prof_moe_inv_mid_us += (t_p2 - t_p1);

    constexpr int kNumExp = 256;
    const uint16_t* mm_host = static_cast<const uint16_t*>(pf_mm_vaddr);

    struct ExpSlice {
      int exp = 0;
      int hit_off = 0;
      int valid_rows = 0;
      int slot_off = 0;
    };
    struct ExpJob {
      int count = 1;
      int st_idx = 0;
      int M = 0;
      ExpSlice sl[cv84x6::q4expert::kMaxWidth]{};
    };
    struct Wave {
      std::vector<ExpJob> jobs;
      std::vector<ExpSlice> slices;
      int used_rows = 0;
      int valid_rows = 0;
      int tpu_gather_st = -1;
      int tpu_gather_R = 0;
    };
    std::vector<Wave> waves;
    std::vector<ExpJob> jobs;
    const int* hit_tok = nullptr;

    const bool tpu_rg_avail = (pf_row_gather_net != nullptr && !pf_row_gather_lens.empty() &&
                               pf_row_gather_net->stages[0].input_shapes[0].dims[0] == pf_max_len &&
                               pf_row_gather_lens.front() <= exp_bank_rows);
    const bool use_tpu_gath_all = (tpu_row_gather_mode == 2 && tpu_rg_avail);
    const bool use_tpu_gath_w0 = (tpu_row_gather_mode == 1 && tpu_rg_avail);
    const int rg_max_rows = tpu_rg_avail ? std::min(exp_bank_rows, pf_row_gather_lens.back()) : exp_bank_rows;

    auto run_plan = [&]() -> bool {
      hit_tok = routing.group(vL, pf_tk_idx_vaddr, pf_tk_w_vaddr, idx_is_i32, idx_is_f32, w_is_f32);
      const auto& exp_cnt = routing.count;
      const auto& exp_off = routing.offset;
      const int n_stages = static_cast<int>(pf_exp_lens.size());
      std::vector<std::vector<ExpSlice>> buckets(static_cast<size_t>(n_stages));
      for (int e = 0; e < kNumExp; ++e) {
        const int c = exp_cnt[e];
        if (c <= 0) continue;
        int pos = 0;
        while (pos < c) {
          const int chunk = std::min(c - pos, pf_exp_max_len);
          const int st = pick_pf_exp_stage(chunk);
          if (st < 0) return false;
          buckets[size_t(st)].push_back(ExpSlice{e, exp_off[e] + pos, chunk, 0});
          pos += chunk;
        }
      }

      jobs.reserve(kNumExp);
      if (exp_direct) {
        std::vector<ExpSlice> order;
        order.reserve(kNumExp);
        for (auto it = buckets.rbegin(); it != buckets.rend(); ++it)
          order.insert(order.end(), it->begin(), it->end());
        const auto cuts = cv84x6::q4expert::plan(order, direct_sizes, exp_bank_rows, direct_launch_rows, expert_index);
        if (cuts.empty() && !order.empty()) return false;
        for (size_t i = 0; i < order.size(); i += cuts[i].width) {
          auto& job = jobs.emplace_back();
          job.count = cuts[i].width;
          job.st_idx = cuts[i].stage;
          job.M = direct_sizes[job.count][job.st_idx];
          std::copy_n(order.begin() + i, job.count, job.sl);
        }
      } else {
        const char* no4_env = std::getenv("CV_Q4F_NO_EXP_4X");
        const bool disable_4x = (no4_env && std::strcmp(no4_env, "1") == 0);
        const char* no2_env = std::getenv("CV_Q4F_NO_EXP_2X");
        const bool disable_2x = (no2_env && std::strcmp(no2_env, "1") == 0);
        for (int st = n_stages - 1; st >= 0; --st) {
          const auto& bvec = buckets[size_t(st)];
          if (bvec.empty()) continue;
          const int M = pf_exp_lens[size_t(st)];
          const int st4 = (!disable_4x && pf_expert_mlp_4x_net && exp_mlp_packed_scales)
                              ? pick_pf_exp_4x_stage(M)
                              : -1;
          const int st2 = (!disable_2x && pf_expert_mlp_2x_net) ? pick_pf_exp_2x_stage(M) : -1;
          size_t i = 0;
          if (st4 >= 0) {
            for (; i + 3 < bvec.size(); i += 4) {
              ExpJob jb{};
              jb.count = 4;
              jb.st_idx = st4;
              jb.M = M;
              for (int k = 0; k < 4; ++k) jb.sl[k] = bvec[i + size_t(k)];
              jobs.push_back(jb);
            }
          }
          if (st2 >= 0) {
            for (; i + 1 < bvec.size(); i += 2) {
              ExpJob jb{};
              jb.count = 2;
              jb.st_idx = st2;
              jb.M = M;
              jb.sl[0] = bvec[i];
              jb.sl[1] = bvec[i + 1];
              jobs.push_back(jb);
            }
          }
          for (; i < bvec.size(); ++i) {
            ExpJob jb{};
            jb.count = 1;
            jb.st_idx = st;
            jb.M = M;
            jb.sl[0] = bvec[i];
            jobs.push_back(jb);
          }
        }
      }

      auto append_job_to_wave = [](Wave& wv, ExpJob jb) {
        for (int k = 0; k < jb.count; ++k) {
          jb.sl[k].slot_off = wv.used_rows;
          wv.used_rows += jb.M;
          wv.valid_rows += jb.sl[k].valid_rows;
          wv.slices.push_back(jb.sl[k]);
        }
        wv.jobs.push_back(jb);
      };

      constexpr int kMaxWaveJobs = 96;
      if (!jobs.empty()) {
        Wave cur;
        for (const auto& job : jobs) {
          const int need = job.count * job.M;
          const int max_bank = (use_tpu_gath_all || (use_tpu_gath_w0 && waves.empty()))
                                   ? rg_max_rows
                                   : exp_bank_rows;
          const int cap_rows = waves.empty() ? std::min(max_bank, 512) : max_bank;
          if ((!cur.jobs.empty()) &&
              (cur.used_rows + need > cap_rows || static_cast<int>(cur.jobs.size()) >= kMaxWaveJobs)) {
            waves.push_back(std::move(cur));
            cur = Wave{};
          }
          append_job_to_wave(cur, job);
        }
        if (!cur.jobs.empty()) waves.push_back(std::move(cur));

        // Peel a compact weight-bound tail wave (<= 384 rows of smallest M=16/32 experts) off the last wave
        // so TPU hides the penultimate wave's large reduce_wave and post-TPU scat_last reduces <= 384 rows!
        if (waves.size() >= 2 && waves.back().used_rows > 512 && waves.back().jobs.size() > 2) {
          Wave& last = waves.back();
          int peel_rows = 0;
          size_t peel_jobs = 0;
          for (size_t ri = last.jobs.size(); ri > 1; --ri) {
            const auto& j = last.jobs[ri - 1];
            const int jrows = j.count * j.M;
            if (peel_rows + jrows > 384 && peel_jobs > 0) break;
            if (peel_rows + jrows > 512) break;
            peel_rows += jrows;
            ++peel_jobs;
          }
          if (peel_jobs > 0 && peel_jobs < last.jobs.size()) {
            const size_t keep_n = last.jobs.size() - peel_jobs;
            Wave tail_w;
            for (size_t ji = keep_n; ji < last.jobs.size(); ++ji) {
              append_job_to_wave(tail_w, last.jobs[ji]);
            }
            std::vector<ExpJob> kept(last.jobs.begin(), last.jobs.begin() + ptrdiff_t(keep_n));
            last = Wave{};
            for (const auto& jb : kept) append_job_to_wave(last, jb);
            waves.push_back(std::move(tail_w));
          }
        }

        for (size_t wi = 0; wi < waves.size(); ++wi) {
          const bool want_tpu_rg = use_tpu_gath_all || (use_tpu_gath_w0 && wi == 0);
          if (want_tpu_rg && waves[wi].used_rows <= rg_max_rows) {
            const int st = pick_pf_row_gather_stage(waves[wi].used_rows);
            if (st >= 0 && pf_row_gather_lens[size_t(st)] <= exp_bank_rows) {
              waves[wi].tpu_gather_st = st;
              waves[wi].tpu_gather_R = pf_row_gather_lens[size_t(st)];
            }
          }
        }
      }
      return true;
    };

    // In TPU row-gather "all" mode, CPU never reads pf_mm_buf -> skip the 8 MiB D-cache invalidation completely!
    bool mm_invalidated = false;
    auto invalidate_mm_buf = [&]() -> bool {
      if (mm_invalidated) return true;
      if (mm_valid_bytes >= (1u << 20) && pool4.started && pool4.num_threads >= 3) {
        std::atomic<bool> ok_inv{true};
        pool4.run_n(3, [&](int tid, int nt) {
          const size_t off = ((mm_valid_bytes * size_t(tid)) / size_t(nt)) & ~size_t(4095);
          const size_t end = (tid + 1 == nt)
                                 ? mm_valid_bytes
                                 : (((mm_valid_bytes * size_t(tid + 1)) / size_t(nt)) & ~size_t(4095));
          if (end > off) {
            if (bm_mem_invalidate_partial_device_mem(dev, &pf_mm_buf, static_cast<unsigned int>(off),
                                                     static_cast<unsigned int>(end - off)) != BM_SUCCESS) {
              ok_inv.store(false, std::memory_order_relaxed);
            }
          }
        });
        if (!ok_inv.load(std::memory_order_relaxed)) return false;
      } else if (bm_mem_invalidate_partial_device_mem(dev, &pf_mm_buf, 0,
                                                      static_cast<unsigned int>(mm_valid_bytes)) != BM_SUCCESS) {
        return false;
      }
      mm_invalidated = true;
      return true;
    };

    if (use_tpu_gath_all || use_tpu_gath_w0) {
      if (!run_plan()) return false;
    } else if (mm_valid_bytes >= (1u << 20) && pool4.started && pool4.num_threads >= 4) {
      std::atomic<bool> ok_all{true};
      pool4.run_n(4, [&](int tid, int /*nt*/) {
        if (tid == 0) {
          if (!run_plan()) ok_all.store(false, std::memory_order_relaxed);
        } else {
          const size_t part = size_t(tid - 1);
          const size_t off = ((mm_valid_bytes * part) / 3u) & ~size_t(4095);
          const size_t end = (part == 2u)
                                 ? mm_valid_bytes
                                 : (((mm_valid_bytes * (part + 1u)) / 3u) & ~size_t(4095));
          if (end > off) {
            if (bm_mem_invalidate_partial_device_mem(dev, &pf_mm_buf, static_cast<unsigned int>(off),
                                                     static_cast<unsigned int>(end - off)) != BM_SUCCESS) {
              ok_all.store(false, std::memory_order_relaxed);
            }
          }
        }
      });
      if (!ok_all.load(std::memory_order_relaxed)) return false;
      mm_invalidated = true;
    } else {
      if (!invalidate_mm_buf()) return false;
      if (!run_plan()) return false;
    }
    const double t_p3 = profile ? now_us() : 0.0;
    if (profile) {
      prof_moe_plan_us += (t_p3 - t_p2);
      prof_moe_calls += 1;
      prof_moe_waves += static_cast<int>(waves.size());
      for (const auto& j : jobs) {
        if (j.count == 12) ++prof_moe_12x_jobs;
        else if (j.count == 8) ++prof_moe_8x_jobs;
        else if (j.count == 4) ++prof_moe_4x_jobs;
        else if (j.count == 2) ++prof_moe_2x_jobs;
        else ++prof_moe_1x_jobs;
      }
    }

    const size_t tot_e = size_t(vL) * kHidden;
    if (pf_moe_acc_f32.size() < tot_e) pf_moe_acc_f32.resize(tot_e, 0.0f);
    float* acc_ptr = pf_moe_acc_f32.data();
    uint16_t* dst_acc = static_cast<uint16_t*>(pf_moe_acc_vaddr);
    const int cpu_nt = (moe_pool_threads > 0)
                           ? std::min(pool4.num_threads, moe_pool_threads)
                           : ((moe_async_launch && pool4.num_threads >= 8) ? (pool4.num_threads - 2) : pool4.num_threads);

    if (waves.empty()) {
      std::memset(dst_acc, 0, mm_valid_bytes);
      if (moe_acc_cached) {
        if (!flush_cached(pf_moe_acc_buf, mm_valid_bytes)) return false;
      } else {
        cpu_dsb_sy();
      }
    } else {
      constexpr size_t kGwStride = 512u * 1024u;
      constexpr size_t kGsStride = 16u * 32u * 16u * 2u;
      constexpr size_t kUwStride = 512u * 1024u;
      constexpr size_t kUsStride = 16u * 32u * 16u * 2u;
      constexpr size_t kDwStride = 2048u * 256u;
      constexpr size_t kDsStride = 4u * 2048u * 2u;
      const auto& coeff = layer_exp_coeff[lid];
      const uint64_t packed_s_base = exp_mlp_packed_scales ? ensure_packed_scales_for_layer(lid) : 0ull;
      const uint64_t x_base[2] = {bm_mem_get_device_addr(pf_exp_x_buf[0]), bm_mem_get_device_addr(pf_exp_x_buf[1])};
      const uint64_t y_base[2] = {bm_mem_get_device_addr(pf_exp_y_buf[0]), bm_mem_get_device_addr(pf_exp_y_buf[1])};

      // Gather wave into pf_exp_x_buf[bank]: either TPU row-gather index prep (~15 us) or 8-core CPU gather.
      auto gather_wave = [&](const Wave& wv, int bank) -> bool {
        if (wv.tpu_gather_st >= 0) {
          int32_t* idx_dst = static_cast<int32_t*>(pf_row_gather_idx_vaddr[bank]);
          std::memset(idx_dst, 0, size_t(wv.tpu_gather_R) * 4u);
          for (const auto& sl : wv.slices) {
            int32_t* d = idx_dst + sl.slot_off;
            for (int r = 0; r < sl.valid_rows; ++r) {
              d[r] = hit_tok[size_t(sl.hit_off + r)];
            }
          }
          cpu_dsb_sy();
          return true;
        }
        if (!mm_invalidated && !invalidate_mm_buf()) return false;
        uint16_t* dst_base = static_cast<uint16_t*>(pf_exp_x_vaddr[bank]);
        const size_t ns = wv.slices.size();
        const int total_r = wv.valid_rows;
        if (total_r > 0 && ns > 0) {
          if (total_r >= 128 && cpu_nt > 1) {
            std::vector<int> sl_off(ns + 1, 0);
            for (size_t si = 0; si < ns; ++si) sl_off[si + 1] = sl_off[si] + wv.slices[si].valid_rows;
            pool4.run_n(cpu_nt, [&](int tid, int nt) {
              const int r_lo = (total_r * tid) / nt;
              const int r_hi = (total_r * (tid + 1)) / nt;
              if (r_lo >= r_hi) return;
              size_t si = static_cast<size_t>(
                  std::upper_bound(sl_off.begin() + 1, sl_off.end(), r_lo) - sl_off.begin() - 1);
              int r_cur = r_lo;
              while (r_cur < r_hi && si < ns) {
                const auto& sl = wv.slices[si];
                const int local_start = r_cur - sl_off[si];
                const int local_end = std::min(sl.valid_rows, r_hi - sl_off[si]);
                uint16_t* dst = dst_base + size_t(sl.slot_off + local_start) * kHidden;
                for (int r = local_start; r < local_end; ++r) {
                  const int tok = hit_tok[size_t(sl.hit_off + r)];
                  std::memcpy(dst, mm_host + size_t(tok) * kHidden, kHidden * 2);
                  dst += kHidden;
                }
                r_cur += (local_end - local_start);
                ++si;
              }
            });
          } else {
            for (size_t si = 0; si < ns; ++si) {
              const auto& sl = wv.slices[si];
              uint16_t* dst = dst_base + size_t(sl.slot_off) * kHidden;
              for (int r = 0; r < sl.valid_rows; ++r) {
                const int tok = hit_tok[size_t(sl.hit_off + r)];
                std::memcpy(dst + size_t(r) * kHidden, mm_host + size_t(tok) * kHidden, kHidden * 2);
              }
            }
          }
        }
        if (exp_x_cached) {
          const size_t fl_bytes = size_t(wv.used_rows) * kHidden * 2;
          return flush_cached(pf_exp_x_buf[bank], fl_bytes);
        }
        cpu_dsb_sy();
        return true;
      };

      auto fill_7 = [&](bm_tensor_t* ins, const bm_net_info_t* net, const bm_stage_info_t& st,
                        int base_idx, int bank, const ExpSlice& sl, int M) {
        const size_t xyb = size_t(M) * kHidden * 2;
        const size_t off_b = size_t(sl.slot_off) * kHidden * 2;
        const size_t e = size_t(sl.exp);
        ins[base_idx + 0] = make_t(bm_mem_from_device(x_base[bank] + off_b, xyb), net->input_dtypes[base_idx + 0], st.input_shapes[base_idx + 0]);
        ins[base_idx + 1] = make_t(bm_mem_from_device(coeff.gw + e * kGwStride, kGwStride), net->input_dtypes[base_idx + 1], st.input_shapes[base_idx + 1]);
        ins[base_idx + 2] = make_t(bm_mem_from_device(coeff.gs + e * kGsStride, kGsStride), net->input_dtypes[base_idx + 2], st.input_shapes[base_idx + 2]);
        ins[base_idx + 3] = make_t(bm_mem_from_device(coeff.uw + e * kUwStride, kUwStride), net->input_dtypes[base_idx + 3], st.input_shapes[base_idx + 3]);
        ins[base_idx + 4] = make_t(bm_mem_from_device(coeff.us + e * kUsStride, kUsStride), net->input_dtypes[base_idx + 4], st.input_shapes[base_idx + 4]);
        ins[base_idx + 5] = make_t(bm_mem_from_device(coeff.dw + e * kDwStride, kDwStride), net->input_dtypes[base_idx + 5], st.input_shapes[base_idx + 5]);
        ins[base_idx + 6] = make_t(bm_mem_from_device(coeff.ds + e * kDsStride, kDsStride), net->input_dtypes[base_idx + 6], st.input_shapes[base_idx + 6]);
      };

      auto launch_wave_only = [&](const Wave& wv, int bank) -> bool {
        if (wv.tpu_gather_st >= 0) {
          const auto* gnet = pf_row_gather_net;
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
          if (exp_mlp_packed_scales || exp_direct) {
            const auto* net = exp_direct ? direct_mlp[job.count]
                              : (job.count == 4) ? pf_expert_mlp_4x_net
                              : ((job.count == 2) ? pf_expert_mlp_2x_net : pf_expert_mlp_net);
            const auto& st = net->stages[job.st_idx];
            const size_t tot_xyb = size_t(job.count) * size_t(job.M) * kHidden * 2u;
            const size_t off_b = size_t(job.sl[0].slot_off) * kHidden * 2u;
            bm_tensor_t ins[1 + 2 * cv84x6::q4expert::kMaxWidth];
            ins[0] = make_t(bm_mem_from_device(x_base[bank] + off_b, tot_xyb), net->input_dtypes[0], st.input_shapes[0]);
            for (int k = 0; k < job.count; ++k) {
              const size_t e = size_t(job.sl[k].exp);
              if (exp_direct) {
                // From up to gate (517 expert strides), and from down to up
                // (25281 scale strides). No extra scale allocation or copy.
                const int wi = 1 + 2 * k;
                auto w = bm_mem_from_device(coeff.uw + e * kUwStride, 517 * kUwStride);
                auto s = bm_mem_from_device(coeff.ds + e * kDsStride, 25281 * kDsStride);
                ins[wi] = make_t(w, net->input_dtypes[wi], st.input_shapes[wi]);
                ins[wi + 1] = make_t(s, net->input_dtypes[wi + 1], st.input_shapes[wi + 1]);
                continue;
              }
              const int bi = 1 + k * 4;
              ins[bi + 0] = make_t(bm_mem_from_device(coeff.gw + e * kGwStride, kGwStride), net->input_dtypes[bi + 0], st.input_shapes[bi + 0]);
              ins[bi + 1] = make_t(bm_mem_from_device(coeff.uw + e * kUwStride, kUwStride), net->input_dtypes[bi + 1], st.input_shapes[bi + 1]);
              ins[bi + 2] = make_t(bm_mem_from_device(coeff.dw + e * kDwStride, kDwStride), net->input_dtypes[bi + 2], st.input_shapes[bi + 2]);
              ins[bi + 3] = make_t(bm_mem_from_device(packed_s_base + e * kPackedScaleExpertBytes, kPackedScaleExpertBytes),
                                   net->input_dtypes[bi + 3], st.input_shapes[bi + 3]);
            }
            bm_tensor_t out0 = make_t(bm_mem_from_device(y_base[bank] + off_b, tot_xyb),
                                      net->output_dtypes[0], st.output_shapes[0]);
            if (!launch(net, ins, &out0)) return false;
          } else {
            const size_t xyb = size_t(job.M) * kHidden * 2u;
            if (job.count == 2) {
              const auto* net = pf_expert_mlp_2x_net;
              const auto& st = net->stages[job.st_idx];
              bm_tensor_t ins[14];
              fill_7(ins, net, st, 0, bank, job.sl[0], job.M);
              fill_7(ins, net, st, 7, bank, job.sl[1], job.M);
              bm_tensor_t outs[2] = {
                  make_t(bm_mem_from_device(y_base[bank] + size_t(job.sl[0].slot_off) * kHidden * 2, xyb), net->output_dtypes[0], st.output_shapes[0]),
                  make_t(bm_mem_from_device(y_base[bank] + size_t(job.sl[1].slot_off) * kHidden * 2, xyb), net->output_dtypes[1], st.output_shapes[1]),
              };
              if (!launch(net, ins, outs)) return false;
            } else {
              const auto* net = pf_expert_mlp_net;
              const auto& st = net->stages[job.st_idx];
              bm_tensor_t ins[7];
              fill_7(ins, net, st, 0, bank, job.sl[0], job.M);
              bm_tensor_t out0 = make_t(bm_mem_from_device(y_base[bank] + size_t(job.sl[0].slot_off) * kHidden * 2, xyb),
                                        net->output_dtypes[0], st.output_shapes[0]);
              if (!launch(net, ins, &out0)) return false;
            }
          }
        }
        return true;
      };

      // Register-tiled zero-bounce Token-Major reduction per wave:
      // - Parallel 4-thread page-aligned D-cache invalidation of pf_exp_y_buf[bank]
      // - Eliminates zero_acc completely (first hit initializes NEON accumulators directly)
      // - h-outer / k-inner 16-element NEON register tiling eliminates 8 KiB row_acc stack bounce
      // - Fuses BF16 conversion directly from registers to WC pf_moe_acc_buf on each token's final wave!
      auto reduce_wave = [&](const Wave& wv, int bank) -> bool {
        const size_t inv_bytes = size_t(wv.used_rows) * kHidden * 2;
        if (inv_bytes >= (1u << 20) && cpu_nt >= 4 && pool4.started) {
          const int inv_nt = std::min(4, cpu_nt);
          std::atomic<bool> inv_ok{true};
          pool4.run_n(inv_nt, [&](int tid, int nt) {
            const size_t off = ((inv_bytes * size_t(tid)) / size_t(nt)) & ~size_t(4095);
            const size_t end = (tid + 1 == nt)
                                   ? inv_bytes
                                   : (((inv_bytes * size_t(tid + 1)) / size_t(nt)) & ~size_t(4095));
            if (end > off) {
              if (bm_mem_invalidate_partial_device_mem(dev, &pf_exp_y_buf[bank],
                                                       static_cast<unsigned int>(off),
                                                       static_cast<unsigned int>(end - off)) != BM_SUCCESS) {
                inv_ok.store(false, std::memory_order_relaxed);
              }
            }
          });
          if (!inv_ok.load(std::memory_order_relaxed)) return false;
        } else if (bm_mem_invalidate_partial_device_mem(dev, &pf_exp_y_buf[bank], 0,
                                                        static_cast<unsigned int>(inv_bytes)) != BM_SUCCESS) {
          return false;
        }
        return routing.reduce<kHidden>(wv, vL,
            static_cast<const uint16_t*>(pf_exp_y_vaddr[bank]), acc_ptr, dst_acc, pool4, cpu_nt);
      };

      // Asynchronous double-buffered wave pipeline with dedicated TPU launch+sync worker:
      // While LaunchWorker fires & syncs Wave wi on bank (wi & 1), Main + FastPool reduces
      // Wave wi-1 and gathers Wave wi+1 into bank ((wi + 1) & 1) completely in parallel!
      auto fence = [&](bool offloaded) {
        return (offloaded && sync_each) || plan_.sync(dev) == BM_SUCCESS;
      };
      auto finish = [&] {
        for (int t = 0; t < vL; ++t) {
          if (routing.empty(t)) {
            std::memset(dst_acc + size_t(t) * kHidden, 0, kHidden * 2);
          }
        }
        if (moe_acc_cached) {
          if (!flush_cached(pf_moe_acc_buf, mm_valid_bytes)) return false;
        } else {
          cpu_dsb_sy();
        }
        return true;
      };
      cv84x6::experts::WaveProfile times{
          prof_moe_gather0_us, prof_moe_pipe_sync_us, prof_moe_pipe_cpu_us, prof_moe_scatter_last_us};
      if (!moe_launcher.run(waves, gather_wave, launch_wave_only, fence, reduce_wave, finish,
                            profile ? &times : nullptr)) return false;
    }

    const double thc0 = profile_ops ? now_us() : 0.0;
    const auto* add_net = pf_hc_add_net;
    const auto& ast = add_net->stages[pf_st];
    bm_tensor_t ains[3] = {
        make_t(res_shared, add_net->input_dtypes[0], ast.input_shapes[0]),
        make_t(view_mem(pf_moe_acc_buf, 0, mm_pad_bytes), add_net->input_dtypes[1], ast.input_shapes[1]),
        make_t(view_mem(pf_minj_buf, 0, size_t(L) * 4 * 2), add_net->input_dtypes[2], ast.input_shapes[2]),
    };
    bm_tensor_t aout = make_t(res_out, add_net->output_dtypes[0], ast.output_shapes[0]);
    if (!launch(add_net, ains, &aout)) return false;
    if (profile_ops) {
      if (plan_.sync(dev) != BM_SUCCESS) return false;
      prof_pf_hc_us += (now_us() - thc0);
    }
    return true;
  }

  // Execute MoE (zero-copy A16MatMul expert MLP if available, else legacy cap-16 FW_BMNET_MLP) + TPU HC add.
  bool launch_pf_moe_and_add(int lid, int pf_st, int pad_L, int valid_L,
                             bm_device_mem_t res_shared, bm_device_mem_t res_out) {
    if (use_expert_mlp_moe) {
      return launch_pf_expert_mlp_moe(lid, pf_st, pad_L, valid_L, res_shared, res_out);
    }
    const int L = pad_L;
    const int vL = std::min(valid_L, pad_L);
    if (plan_.sync(dev) != BM_SUCCESS) return false;
    const size_t mm_pad_bytes = size_t(L) * kHidden * 2;
    const size_t mm_valid_bytes = size_t(vL) * kHidden * 2;
    const bool w_is_f32 = (pf_mid_net[lid]->output_dtypes[4] == BM_FLOAT32);
    const size_t tk_bytes = size_t(vL) * 8 * (w_is_f32 ? 4u : 2u);
    const bool idx_is_i32 = (pf_mid_net[lid]->output_dtypes[3] == BM_INT32);
    const bool idx_is_f32 = (pf_mid_net[lid]->output_dtypes[3] == BM_FLOAT32);
    const size_t idx_bytes = size_t(vL) * 8 * ((idx_is_i32 || idx_is_f32) ? 4u : 2u);
    if (mm_valid_bytes >= (1u << 20) && pool4.started && pool4.num_threads >= 4) {
      std::atomic<bool> inv_ok{true};
      pool4.run_n(4, [&](int tid, int nt) {
        const size_t off = ((mm_valid_bytes * size_t(tid)) / size_t(nt)) & ~size_t(4095);
        const size_t end = (tid + 1 == nt)
                               ? mm_valid_bytes
                               : (((mm_valid_bytes * size_t(tid + 1)) / size_t(nt)) & ~size_t(4095));
        if (end > off) {
          if (bm_mem_invalidate_partial_device_mem(dev, &pf_mm_buf, static_cast<unsigned int>(off),
                                                   static_cast<unsigned int>(end - off)) != BM_SUCCESS) {
            inv_ok.store(false, std::memory_order_relaxed);
          }
        }
      });
      if (!inv_ok.load(std::memory_order_relaxed)) return false;
    } else if (bm_mem_invalidate_partial_device_mem(dev, &pf_mm_buf, 0,
                                                    static_cast<unsigned int>(mm_valid_bytes)) != BM_SUCCESS) {
      return false;
    }
    if (bm_mem_invalidate_partial_device_mem(dev, &pf_tk_idx_buf, 0, static_cast<unsigned int>(idx_bytes)) != BM_SUCCESS ||
        bm_mem_invalidate_partial_device_mem(dev, &pf_tk_w_buf, 0, static_cast<unsigned int>(tk_bytes)) != BM_SUCCESS) {
      return false;
    }

    std::vector<int32_t> idx_host(size_t(vL) * 8);
    if (idx_is_i32) {
      std::memcpy(idx_host.data(), pf_tk_idx_vaddr, idx_bytes);
    } else if (idx_is_f32) {
      const float* p = static_cast<const float*>(pf_tk_idx_vaddr);
      for (size_t i = 0; i < idx_host.size(); ++i) idx_host[i] = static_cast<int32_t>(std::lround(p[i]));
    } else {
      const uint16_t* p = static_cast<const uint16_t*>(pf_tk_idx_vaddr);
      for (size_t i = 0; i < idx_host.size(); ++i) idx_host[i] = static_cast<int32_t>(std::lround(bf16_to_f32(p[i])));
    }
    std::vector<uint16_t> w_host_conv;
    const uint16_t* w_host = nullptr;
    if (w_is_f32) {
      w_host_conv.resize(size_t(vL) * 8);
      const float* wp = static_cast<const float*>(pf_tk_w_vaddr);
      for (size_t i = 0; i < w_host_conv.size(); ++i) w_host_conv[i] = f32_to_bf16(wp[i]);
      w_host = w_host_conv.data();
    } else {
      w_host = static_cast<const uint16_t*>(pf_tk_w_vaddr);
    }
    const uint16_t* mm_host = static_cast<const uint16_t*>(pf_mm_vaddr);

    const std::vector<MoeBin> bins = pack_moe_cap16_bins(vL, idx_host.data(), w_host);
    if (bins.empty()) return false;

    std::vector<float> acc_f32(size_t(vL) * kHidden, 0.0f);
    const auto* moe_net = pf_moe_net[lid];

    auto pack_bin = [&](const MoeBin& bin, int bank) {
      uint16_t* dst_mm = static_cast<uint16_t*>(pf_moe_mm_bin_vaddr[bank]);
      for (int r = 0; r < bin.valid_rows; ++r) {
        std::memcpy(dst_mm + size_t(r) * kHidden,
                    mm_host + size_t(bin.row_tok[size_t(r)]) * kHidden,
                    kHidden * 2);
      }
      if (bin.valid_rows < bin.B) {
        std::memset(dst_mm + size_t(bin.valid_rows) * kHidden, 0,
                    size_t(bin.B - bin.valid_rows) * kHidden * 2);
      }
      std::memcpy(pf_moe_idx_bin_vaddr[bank], bin.idx.data(), size_t(bin.B) * 8 * 4);
      std::memcpy(pf_moe_w_bin_vaddr[bank], bin.w_bf16.data(), size_t(bin.B) * 8 * 2);
      cpu_dsb_sy();
    };

    auto launch_bin = [&](const MoeBin& bin, int bank) -> bool {
      const auto& st = moe_net->stages[bin.stage_idx];
      bm_tensor_t ins[3] = {
          make_t(view_mem(pf_moe_mm_bin[bank], 0, size_t(bin.B) * kHidden * 2), moe_net->input_dtypes[0], st.input_shapes[0]),
          make_t(view_mem(pf_moe_idx_bin[bank], 0, size_t(bin.B) * 8 * 4), moe_net->input_dtypes[1], st.input_shapes[1]),
          make_t(view_mem(pf_moe_w_bin[bank], 0, size_t(bin.B) * 8 * 2), moe_net->input_dtypes[2], st.input_shapes[2]),
      };
      bm_tensor_t out0 = make_t(view_mem(pf_moe_out_bin[bank], 0, size_t(bin.B) * kHidden * 2),
                                moe_net->output_dtypes[0], st.output_shapes[0]);
      return launch(moe_net, ins, &out0);
    };

    auto accum_bin = [&](const MoeBin& bin, int bank) -> bool {
      const size_t obytes = size_t(bin.valid_rows) * kHidden * 2;
      if (bm_mem_invalidate_partial_device_mem(dev, &pf_moe_out_bin[bank], 0, static_cast<unsigned int>(obytes)) != BM_SUCCESS) {
        return false;
      }
      const uint16_t* src = static_cast<const uint16_t*>(pf_moe_out_bin_vaddr[bank]);
      for (int r = 0; r < bin.valid_rows; ++r) {
        float* dst = acc_f32.data() + size_t(bin.row_tok[size_t(r)]) * kHidden;
        const uint16_t* row = src + size_t(r) * kHidden;
#if defined(__aarch64__)
        for (int h = 0; h < kHidden; h += 4) {
          uint16x4_t b4 = vld1_u16(row + h);
          float32x4_t f4 = vreinterpretq_f32_u32(vshll_n_u16(b4, 16));
          vst1q_f32(dst + h, vaddq_f32(vld1q_f32(dst + h), f4));
        }
#else
        for (int h = 0; h < kHidden; ++h) dst[h] += bf16_to_f32(row[h]);
#endif
      }
      return true;
    };

    // Double-buffered bin loop: pack(b) & accum(b-1) overlap with TPU running bin(b-1)/bin(b)!
    pack_bin(bins[0], 0);
    if (!launch_bin(bins[0], 0)) return false;
    for (size_t bi = 1; bi < bins.size(); ++bi) {
      const int cur_bank = int(bi & 1u);
      const int prev_bank = 1 - cur_bank;
      pack_bin(bins[bi], cur_bank);
      if (plan_.sync(dev) != BM_SUCCESS) return false;
      if (!launch_bin(bins[bi], cur_bank)) return false;
      if (!accum_bin(bins[bi - 1], prev_bank)) return false;
    }
    if (plan_.sync(dev) != BM_SUCCESS) return false;
    if (!accum_bin(bins.back(), int((bins.size() - 1) & 1u))) return false;

    uint16_t* dst_acc = static_cast<uint16_t*>(pf_moe_acc_vaddr);
    const size_t tot_e = size_t(vL) * kHidden;
    auto cvt_range = [&](size_t lo, size_t hi) {
      const float* sp = acc_f32.data();
#if defined(__aarch64__)
      size_t i = lo;
      for (; i + 4 <= hi; i += 4) {
        vst1_u16(dst_acc + i, cv84x6::q4cpu::f32x4_to_bf16x4_tpu(vld1q_f32(sp + i)));
      }
      for (; i < hi; ++i) dst_acc[i] = f32_to_bf16(sp[i]);
#else
      for (size_t i = lo; i < hi; ++i) dst_acc[i] = f32_to_bf16(sp[i]);
#endif
    };
    if (vL >= 256) {
      std::thread t1(cvt_range, tot_e / 4, tot_e / 2);
      std::thread t2(cvt_range, tot_e / 2, (tot_e * 3) / 4);
      std::thread t3(cvt_range, (tot_e * 3) / 4, tot_e);
      cvt_range(0, tot_e / 4);
      t1.join();
      t2.join();
      t3.join();
    } else {
      cvt_range(0, tot_e);
    }
    cpu_dsb_sy();

    // TPU HC residual add: res_out = res_shared + minj * moe_acc
    const auto* add_net = pf_hc_add_net;
    const auto& ast = add_net->stages[pf_st];
    bm_tensor_t ains[3] = {
        make_t(res_shared, add_net->input_dtypes[0], ast.input_shapes[0]),
        make_t(view_mem(pf_moe_acc_buf, 0, mm_pad_bytes), add_net->input_dtypes[1], ast.input_shapes[1]),
        make_t(view_mem(pf_minj_buf, 0, size_t(L) * 4 * 2), add_net->input_dtypes[2], ast.input_shapes[2]),
    };
    bm_tensor_t aout = make_t(res_out, add_net->output_dtypes[0], ast.output_shapes[0]);
    return launch(add_net, ains, &aout);
  }

  bool launch_pf_lin_layer(int lid, int pf_st, int valid_L,
                           bm_device_mem_t res_in, bm_device_mem_t res_out,
                           bm_device_mem_t ple_emb_m,
                           int cb_in, int cb_out, int pb_in, int pb_out) {
    const int s = lid / 4;
    const int lin_idx = s * kLinearPerStage + (lid % 4);
    if (use_decoupled_pf) {
      const int L = pf_lens[size_t(pf_st)];
      const int vL = std::min(valid_L, L);
      const bool is_padded = (vL < L);
      // 1) Pre-GDN (100% TPU_STATIC)
      bm_device_mem_t mid_res_in = res_in;
      bm_device_mem_t res_shared_view = view_mem(pf_res_shared_buf, 0, size_t(L) * kResDim * 2);
      {
        const double t0 = profile_ops ? now_us() : 0.0;
        const auto* net = pf_pre_net[lid];
        const auto& st = net->stages[pf_st];
        bm_tensor_t ins[4];
        ins[0] = make_t(res_in, net->input_dtypes[0], st.input_shapes[0]);
        ins[1] = make_t(conv_buf[cb_in][lin_idx], net->input_dtypes[1], st.input_shapes[1]);
        bm_tensor_t outs[10];
        outs[0] = make_t(view_mem(pf_gdn_q_buf, 0, size_t(L) * 16 * 128 * 2), net->output_dtypes[0], st.output_shapes[0]);
        outs[1] = make_t(view_mem(pf_gdn_k_buf, 0, size_t(L) * 16 * 128 * 2), net->output_dtypes[1], st.output_shapes[1]);
        outs[2] = make_t(view_mem(pf_gdn_v_buf, 0, size_t(L) * 32 * 128 * 2), net->output_dtypes[2], st.output_shapes[2]);
        outs[3] = make_t(view_mem(pf_gdn_g_buf, 0, size_t(L) * 32 * 2), net->output_dtypes[3], st.output_shapes[3]);
        outs[4] = make_t(view_mem(pf_gdn_beta_buf, 0, size_t(L) * 32 * 2), net->output_dtypes[4], st.output_shapes[4]);
        outs[5] = make_t(view_mem(pf_gate_buf, 0, size_t(L) * 4096 * 2), net->output_dtypes[5], st.output_shapes[5]);
        outs[6] = make_t(view_mem(pf_ainj_buf, 0, size_t(L) * 4 * 2), net->output_dtypes[6], st.output_shapes[6]);
        outs[7] = make_t(conv_buf[cb_out][lin_idx], net->output_dtypes[7], st.output_shapes[7]);
        if (lid == 1) {
          // Per-slot ple_hist_buf is compact (10 rows = 320 KiB); stage 9 history rows into shared
          // pf_ple_hist_scratch[0] ((9 + pf_max_len) rows) so L1 only_merge Concat has full headroom!
          if (bm_memcpy_d2d_byte(dev, pf_ple_hist_scratch[0], 0, ple_hist_buf[pb_in], 0,
                                 size_t(kPleHistCols) * kResDim * 2u) != BM_SUCCESS) {
            return false;
          }
          ins[2] = make_t(ple_emb_m, net->input_dtypes[2], st.input_shapes[2]);
          ins[3] = make_t(view_mem(pf_ple_hist_scratch[0], 0, size_t(kPleHistCols) * kResDim * 2u),
                          net->input_dtypes[3], st.input_shapes[3]);
          outs[8] = make_t(ple_hist_buf[pb_out], net->output_dtypes[8], st.output_shapes[8]);
          // Write x_ple into res_out (non-aliased); mid reads res_out -> res_shared_view; hc_add -> res_out.
          outs[9] = make_t(res_out, net->output_dtypes[9], st.output_shapes[9]);
          mid_res_in = res_out;
        }
        if (!launch(net, ins, outs)) return false;
        if (profile_ops) {
          if (plan_.sync(dev) != BM_SUCCESS) return false;
          prof_pf_pre_us += (now_us() - t0);
        }
      }
      // 2) Guardrail A: Chunked static weight-free GDN strictly over [0..vL) (zero padding rows enter GDN!)
      {
        const double t0 = profile_ops ? now_us() : 0.0;
        const auto* gnet = pf_gdn_net;
        int gdn_queued = 0;
        for (int off = 0; off < vL; ) {
          const int g_st = pick_pf_gdn_stage_le(vL - off);
          if (g_st < 0) return false;
          const int gL = pf_gdn_lens[size_t(g_st)];
          const auto& gst = gnet->stages[g_st];
          const int gC = gst.input_shapes[6].dims[0];
          const bm_device_mem_t& g_tril_t = (gC == 4) ? pf_gdn_c4.tril_t : (gC == 16 ? pf_gdn_c16.tril_t : pf_gdn_tril_t);
          const bm_device_mem_t& g_tril_inc = (gC == 4) ? pf_gdn_c4.tril_inc : (gC == 16 ? pf_gdn_c16.tril_inc : pf_gdn_tril_inc);
          const bm_device_mem_t& g_bm = (gC == 4) ? pf_gdn_c4.block_masks : (gC == 16 ? pf_gdn_c16.block_masks : pf_gdn_block_masks);
          const bm_device_mem_t& g_eye = (gC == 4) ? pf_gdn_c4.eye : (gC == 16 ? pf_gdn_c16.eye : pf_gdn_eye);
          bm_tensor_t gins[10] = {
              make_t(view_mem(pf_gdn_q_buf, size_t(off) * 16 * 128 * 2, size_t(gL) * 16 * 128 * 2), gnet->input_dtypes[0], gst.input_shapes[0]),
              make_t(view_mem(pf_gdn_k_buf, size_t(off) * 16 * 128 * 2, size_t(gL) * 16 * 128 * 2), gnet->input_dtypes[1], gst.input_shapes[1]),
              make_t(view_mem(pf_gdn_v_buf, size_t(off) * 32 * 128 * 2, size_t(gL) * 32 * 128 * 2), gnet->input_dtypes[2], gst.input_shapes[2]),
              make_t(view_mem(pf_gdn_g_buf, size_t(off) * 32 * 2, size_t(gL) * 32 * 2), gnet->input_dtypes[3], gst.input_shapes[3]),
              make_t(view_mem(pf_gdn_beta_buf, size_t(off) * 32 * 2, size_t(gL) * 32 * 2), gnet->input_dtypes[4], gst.input_shapes[4]),
              make_t(rec_buf[lin_idx], gnet->input_dtypes[5], gst.input_shapes[5]),
              make_t(g_tril_t, gnet->input_dtypes[6], gst.input_shapes[6]),
              make_t(g_tril_inc, gnet->input_dtypes[7], gst.input_shapes[7]),
              make_t(g_bm, gnet->input_dtypes[8], gst.input_shapes[8]),
              make_t(g_eye, gnet->input_dtypes[9], gst.input_shapes[9]),
          };
          bm_tensor_t gouts[2] = {
              make_t(view_mem(pf_gdn_core_buf, size_t(off) * 32 * 128 * 2, size_t(gL) * 32 * 128 * 2), gnet->output_dtypes[0], gst.output_shapes[0]),
              make_t(pf_rec_tmp, gnet->output_dtypes[1], gst.output_shapes[1]),
          };
          if (!launch(gnet, gins, gouts)) return false;
          std::swap(rec_buf[lin_idx], pf_rec_tmp);
          std::swap(rec_vaddr[lin_idx], pf_rec_tmp_vaddr);
          off += gL;
          ++gdn_queued;
          // Keep in-flight launches strictly below the 16-slot CV84X6 hardware queue even for e.g. vL=2044.
          if (off < vL && (gdn_queued & 7) == 0 && !profile_ops) {
            if (plan_.sync(dev) != BM_SUCCESS) return false;
          }
        }
        if (profile_ops) {
          if (plan_.sync(dev) != BM_SUCCESS) return false;
          prof_pf_gdn_us += (now_us() - t0);
        }
      }
      // 3) Post-GDN pre-MoE (100% TPU_STATIC: norm+gate+o_proj+hc+shared+router)
      {
        const double t0 = profile_ops ? now_us() : 0.0;
        const auto* mnet = pf_mid_net[lid];
        const auto& mst = mnet->stages[pf_st];
        const bool idx_is_32 = (mnet->output_dtypes[3] == BM_INT32 || mnet->output_dtypes[3] == BM_FLOAT32);
        bm_tensor_t mins[4] = {
            make_t(mid_res_in, mnet->input_dtypes[0], mst.input_shapes[0]),
            make_t(view_mem(pf_gdn_core_buf, 0, size_t(L) * 32 * 128 * 2), mnet->input_dtypes[1], mst.input_shapes[1]),
            make_t(view_mem(pf_gate_buf, 0, size_t(L) * 4096 * 2), mnet->input_dtypes[2], mst.input_shapes[2]),
            make_t(view_mem(pf_ainj_buf, 0, size_t(L) * 4 * 2), mnet->input_dtypes[3], mst.input_shapes[3]),
        };
        // Write res_shared into dedicated pf_res_shared_buf (zero input/output aliasing!)
        bm_tensor_t mouts[5] = {
            make_t(res_shared_view, mnet->output_dtypes[0], mst.output_shapes[0]),
            make_t(view_mem(pf_mm_buf, 0, size_t(L) * kHidden * 2), mnet->output_dtypes[1], mst.output_shapes[1]),
            make_t(view_mem(pf_minj_buf, 0, size_t(L) * 4 * 2), mnet->output_dtypes[2], mst.output_shapes[2]),
            make_t(view_mem(pf_tk_idx_buf, 0, size_t(L) * 8 * (idx_is_32 ? 4u : 2u)), mnet->output_dtypes[3], mst.output_shapes[3]),
            make_t(view_mem(pf_tk_w_buf, 0, size_t(L) * 8 * ((mnet->output_dtypes[4] == BM_FLOAT32) ? 4u : 2u)), mnet->output_dtypes[4], mst.output_shapes[4]),
        };
        if (!launch(mnet, mins, mouts)) return false;
        if (profile_ops) {
          if (plan_.sync(dev) != BM_SUCCESS) return false;
          prof_pf_mid_us += (now_us() - t0);
        }
      }
      // 3b) Guardrail A tail-state fixup when padded: overwrite conv_buf[cb_out][lin_idx] (and ple_hist_buf[pb_out]
      //     on L1) with 100% bit-exact final real rows [vL - tail_L .. vL) using dead pre-GDN scratch buffers.
      if (is_padded) {
        const double t0 = profile_ops ? now_us() : 0.0;
        const int tail_L = (lid == 1) ? pick_pf_tail_len(16) : pick_pf_tail_len(4);
        const int tail_st = pick_pf_len_stage(tail_L);
        if (tail_L <= 0 || tail_st < 0 || vL < tail_L) return false;
        const int tail_off = vL - tail_L;
        const auto* net = pf_pre_net[lid];
        const auto& tst = net->stages[tail_st];
        bm_tensor_t tins[4];
        tins[0] = make_t(view_mem(res_in, size_t(tail_off) * kResDim * 2, size_t(tail_L) * kResDim * 2),
                         net->input_dtypes[0], tst.input_shapes[0]);
        tins[1] = make_t(conv_buf[cb_in][lin_idx], net->input_dtypes[1], tst.input_shapes[1]);
        bm_tensor_t touts[10];
        touts[0] = make_t(view_mem(pf_gdn_q_buf, 0, size_t(tail_L) * 16 * 128 * 2), net->output_dtypes[0], tst.output_shapes[0]);
        touts[1] = make_t(view_mem(pf_gdn_k_buf, 0, size_t(tail_L) * 16 * 128 * 2), net->output_dtypes[1], tst.output_shapes[1]);
        touts[2] = make_t(view_mem(pf_gdn_v_buf, 0, size_t(tail_L) * 32 * 128 * 2), net->output_dtypes[2], tst.output_shapes[2]);
        touts[3] = make_t(view_mem(pf_gdn_g_buf, 0, size_t(tail_L) * 32 * 2), net->output_dtypes[3], tst.output_shapes[3]);
        touts[4] = make_t(view_mem(pf_gdn_beta_buf, 0, size_t(tail_L) * 32 * 2), net->output_dtypes[4], tst.output_shapes[4]);
        touts[5] = make_t(view_mem(pf_gate_buf, 0, size_t(tail_L) * 4096 * 2), net->output_dtypes[5], tst.output_shapes[5]);
        touts[6] = make_t(view_mem(pf_ainj_buf, 0, size_t(tail_L) * 4 * 2), net->output_dtypes[6], tst.output_shapes[6]);
        touts[7] = make_t(conv_buf[cb_out][lin_idx], net->output_dtypes[7], tst.output_shapes[7]);
        if (lid == 1) {
          if (bm_memcpy_d2d_byte(dev, pf_ple_hist_scratch[1], 0, ple_hist_buf[pb_in], 0,
                                 size_t(kPleHistCols) * kResDim * 2u) != BM_SUCCESS) {
            return false;
          }
          tins[2] = make_t(view_mem(ple_emb_m, size_t(tail_off) * kHidden * 2, size_t(tail_L) * kHidden * 2),
                           net->input_dtypes[2], tst.input_shapes[2]);
          tins[3] = make_t(view_mem(pf_ple_hist_scratch[1], 0, size_t(kPleHistCols) * kResDim * 2u),
                           net->input_dtypes[3], tst.input_shapes[3]);
          touts[8] = make_t(ple_hist_buf[pb_out], net->output_dtypes[8], tst.output_shapes[8]);
          touts[9] = make_t(view_mem(res_out, 0, size_t(tail_L) * kResDim * 2), net->output_dtypes[9], tst.output_shapes[9]);
        }
        if (!launch(net, tins, touts)) return false;
        if (profile_ops) {
          if (plan_.sync(dev) != BM_SUCCESS) return false;
          prof_pf_tail_us += (now_us() - t0);
        }
      }
      // 4) MoE (strictly [0..vL)) + TPU HC add -> res_out
      return launch_pf_moe_and_add(lid, pf_st, L, vL, res_shared_view, res_out);
    }

    const auto* net = pf_layer_net[lid];
    const auto& st = net->stages[pf_st];
    bm_tensor_t ins[9];
    ins[0] = make_t(res_in, net->input_dtypes[0], st.input_shapes[0]);
    ins[1] = make_t(conv_buf[cb_in][lin_idx], net->input_dtypes[1], st.input_shapes[1]);
    ins[2] = make_t(rec_buf[lin_idx], net->input_dtypes[2], st.input_shapes[2]);
    ins[3] = make_t(pf_gdn_tril_t, net->input_dtypes[3], st.input_shapes[3]);
    ins[4] = make_t(pf_gdn_tril_inc, net->input_dtypes[4], st.input_shapes[4]);
    ins[5] = make_t(pf_gdn_block_masks, net->input_dtypes[5], st.input_shapes[5]);
    ins[6] = make_t(pf_gdn_eye, net->input_dtypes[6], st.input_shapes[6]);
    bm_tensor_t outs[4];
    outs[0] = make_t(res_out, net->output_dtypes[0], st.output_shapes[0]);
    outs[1] = make_t(conv_buf[cb_out][lin_idx], net->output_dtypes[1], st.output_shapes[1]);
    outs[2] = make_t(pf_rec_tmp, net->output_dtypes[2], st.output_shapes[2]);
    if (lid == 1) {
      if (bm_memcpy_d2d_byte(dev, pf_ple_hist_scratch[0], 0, ple_hist_buf[pb_in], 0,
                             size_t(kPleHistCols) * kResDim * 2u) != BM_SUCCESS) {
        return false;
      }
      ins[7] = make_t(ple_emb_m, net->input_dtypes[7], st.input_shapes[7]);
      ins[8] = make_t(view_mem(pf_ple_hist_scratch[0], 0, size_t(kPleHistCols) * kResDim * 2u),
                      net->input_dtypes[8], st.input_shapes[8]);
      outs[3] = make_t(ple_hist_buf[pb_out], net->output_dtypes[3], st.output_shapes[3]);
    }
    if (!launch(net, ins, outs)) return false;
    std::swap(rec_buf[lin_idx], pf_rec_tmp);
    std::swap(rec_vaddr[lin_idx], pf_rec_tmp_vaddr);
    return true;
  }

  bool launch_pf_attn_cold(int s, int pf_st, int L,
                           bm_device_mem_t res_in, bm_device_mem_t res_out) {
    const auto* net = pf_layer_net[s * 4 + 3];
    const auto& st = net->stages[pf_st];
    bm_tensor_t ins[4] = {
        make_t(res_in, net->input_dtypes[0], st.input_shapes[0]),
        make_t(view_mem(pf_cos_packed_buf, 0, size_t(L) * kRopeDim * 2), net->input_dtypes[1], st.input_shapes[1]),
        make_t(view_mem(pf_sin_packed_buf, 0, size_t(L) * kRopeDim * 2), net->input_dtypes[2], st.input_shapes[2]),
        make_t(pf_causal_mask128, net->input_dtypes[3], st.input_shapes[3]),
    };
    bm_tensor_t outs[4] = {
        make_t(res_out, net->output_dtypes[0], st.output_shapes[0]),
        make_t(view_mem(hk_buf[s], 0, size_t(L) * kKvRowBytes), net->output_dtypes[1], st.output_shapes[1]),
        make_t(view_mem(hv_buf[s], 0, size_t(L) * kKvRowBytes), net->output_dtypes[2], st.output_shapes[2]),
        make_t(view_mem(dev_mixed_hist[s], 0, size_t(L) * kHidden * 2), net->output_dtypes[3], st.output_shapes[3]),
    };
    return launch(net, ins, outs);
  }

  bool launch_pf_attn_warm_causal(int s, int pf_st, int pos, int pad_L, int valid_L,
                                  bm_device_mem_t res_in, bm_device_mem_t res_out) {
    const int L = pad_L;
    const int vL = std::min(valid_L, pad_L);
    const bool is_padded = (vL < L);
    const int total_kv = pos + vL;

    // 1) Pre-FA:
    //    - Exact chunk: zero-copy write directly into hk_buf[s][pos:], hv_buf[s][pos:], dev_mixed_hist[s][pos:]
    //    - Guardrail B padded chunk: write pad_L rows to scratch tmp bufs, then D2D copy STRICTLY valid_L rows
    //      so zero padding rows ever pollute hk/hv/dev_mixed_hist or overflow max_stage_win!
    {
      const double t0 = (profile_ops || (profile && is_padded)) ? now_us() : 0.0;
      const auto* net = pf_attn_pre_net[s];
      const auto& st = net->stages[pf_st];
      bm_tensor_t ins[3] = {
          make_t(res_in, net->input_dtypes[0], st.input_shapes[0]),
          make_t(view_mem(pf_cos_packed_buf, 0, size_t(L) * kRopeDim * 2), net->input_dtypes[1], st.input_shapes[1]),
          make_t(view_mem(pf_sin_packed_buf, 0, size_t(L) * kRopeDim * 2), net->input_dtypes[2], st.input_shapes[2]),
      };
      bm_device_mem_t k_dst = is_padded ? view_mem(pf_k_tmp_buf, 0, size_t(L) * kKvRowBytes)
                                        : view_mem(hk_buf[s], size_t(pos) * kKvRowBytes, size_t(L) * kKvRowBytes);
      bm_device_mem_t v_dst = is_padded ? view_mem(pf_v_tmp_buf, 0, size_t(L) * kKvRowBytes)
                                        : view_mem(hv_buf[s], size_t(pos) * kKvRowBytes, size_t(L) * kKvRowBytes);
      bm_device_mem_t m_dst = is_padded ? view_mem(pf_mixed_tmp_buf, 0, size_t(L) * kHidden * 2)
                                        : view_mem(dev_mixed_hist[s], size_t(pos) * kHidden * 2, size_t(L) * kHidden * 2);
      bm_tensor_t outs[6] = {
          make_t(view_mem(pf_q_buf, 0, size_t(L) * 4096 * 2), net->output_dtypes[0], st.output_shapes[0]),
          make_t(k_dst, net->output_dtypes[1], st.output_shapes[1]),
          make_t(v_dst, net->output_dtypes[2], st.output_shapes[2]),
          make_t(view_mem(pf_gate_buf, 0, size_t(L) * 4096 * 2), net->output_dtypes[3], st.output_shapes[3]),
          make_t(view_mem(pf_ainj_buf, 0, size_t(L) * 4 * 2), net->output_dtypes[4], st.output_shapes[4]),
          make_t(m_dst, net->output_dtypes[5], st.output_shapes[5]),
      };
      if (!launch(net, ins, outs)) return false;
      if (is_padded) {
        if (plan_.sync(dev) != BM_SUCCESS) return false;
        if (bm_memcpy_d2d_byte(dev, hk_buf[s], size_t(pos) * kKvRowBytes,
                               pf_k_tmp_buf, 0, size_t(vL) * kKvRowBytes) != BM_SUCCESS ||
            bm_memcpy_d2d_byte(dev, hv_buf[s], size_t(pos) * kKvRowBytes,
                               pf_v_tmp_buf, 0, size_t(vL) * kKvRowBytes) != BM_SUCCESS ||
            bm_memcpy_d2d_byte(dev, dev_mixed_hist[s], size_t(pos) * kHidden * 2,
                               pf_mixed_tmp_buf, 0, size_t(vL) * kHidden * 2) != BM_SUCCESS) {
          return false;
        }
        if (plan_.sync(dev) != BM_SUCCESS) return false;
        if (profile) prof_pf_attn_pre_us += (now_us() - t0);
      } else if (profile_ops) {
        if (plan_.sync(dev) != BM_SUCCESS) return false;
        prof_pf_attn_pre_us += (now_us() - t0);
      }
    }

    // 2) Guardrail B: Tiled FAttention over contiguous hk_buf[s][0..mk) / hv_buf[s][0..mk)
    //    Covers strictly [0..vL); every column >= pos + vL is strictly masked to -inf.
    //    When all slices fit in pf_fa_mask_slots (4 slots -> covers 2K = 4x512), cache the masks
    //    across all 10 stages and launch every slice back-to-back into TPU FIFO with ZERO sync bubbles!
    const auto* fa_net = pf_fa_net;
    const bool mask_is_f32 = (fa_net->input_dtypes[3] == BM_FLOAT32);
    const size_t mask_elem = mask_is_f32 ? 4u : 2u;
    const uint16_t bf_zero = f32_to_bf16(0.0f);
    const uint16_t bf_neg = f32_to_bf16(-10000.0f);
    const double t_fa0 = profile_ops ? now_us() : 0.0;

    struct CausalFaSlice {
      int off;
      int fa_st;
      int mq;
      int mk;
      int slice_valid;
    };
    std::vector<CausalFaSlice> fa_slices;
    fa_slices.reserve(8);
    for (int off = 0; off < vL; ) {
      const int rem = vL - off;
      const int fa_st = pick_pf_fa_slice(rem, L - off, total_kv);
      if (fa_st < 0) return false;
      const int mq = pf_fa_configs[size_t(fa_st)].first;
      const int mk = pf_fa_configs[size_t(fa_st)].second;
      const int slice_valid = std::min(mq, rem);
      fa_slices.push_back(CausalFaSlice{off, fa_st, mq, mk, slice_valid});
      off += slice_valid;
    }

    auto fill_causal_mask = [&](void* dst_vaddr, int off, int mq, int mk, int slice_valid) {
      if (mask_is_f32) {
        std::vector<float> neg_row(size_t(mk), -1.0e9f);
        float* mp = static_cast<float*>(dst_vaddr);
        for (int r = 0; r < mq; ++r) {
          const int lim = (r < slice_valid) ? (pos + off + r) : 0;
          const int n_zero = std::min(mk, std::max(0, lim + 1));
          float* row = mp + size_t(r) * mk;
          if (n_zero > 0) std::memset(row, 0, size_t(n_zero) * 4u);
          if (n_zero < mk) std::memcpy(row + n_zero, neg_row.data(), size_t(mk - n_zero) * 4u);
        }
      } else {
        std::vector<uint16_t> neg_row(size_t(mk), bf_neg);
        uint16_t* mp = static_cast<uint16_t*>(dst_vaddr);
        for (int r = 0; r < mq; ++r) {
          const int lim = (r < slice_valid) ? (pos + off + r) : 0;
          const int n_zero = std::min(mk, std::max(0, lim + 1));
          uint16_t* row = mp + size_t(r) * mk;
          if (n_zero > 0) {
            if (bf_zero == 0) std::memset(row, 0, size_t(n_zero) * 2u);
            else std::fill(row, row + n_zero, bf_zero);
          }
          if (n_zero < mk) std::memcpy(row + n_zero, neg_row.data(), size_t(mk - n_zero) * 2u);
        }
      }
    };

    const bool use_multi_slot = (fa_slices.size() <= size_t(pf_fa_mask_slots) && pf_fa_mask_stride > 0);
    if (use_multi_slot) {
      const bool cache_hit = (fa_mask_cache_mode == 1 &&
                              fa_mask_c_pos == pos && fa_mask_c_vL == vL && fa_mask_c_L == L);
      if (!cache_hit) {
        uint8_t* base_v = static_cast<uint8_t*>(pf_fa_mask_vaddr);
        for (size_t si = 0; si < fa_slices.size(); ++si) {
          const auto& sl = fa_slices[si];
          fill_causal_mask(base_v + si * pf_fa_mask_stride, sl.off, sl.mq, sl.mk, sl.slice_valid);
        }
        cpu_dsb_sy();
        fa_mask_cache_mode = 1;
        fa_mask_c_pos = pos;
        fa_mask_c_vL = vL;
        fa_mask_c_L = L;
      }
      for (size_t si = 0; si < fa_slices.size(); ++si) {
        const auto& sl = fa_slices[si];
        const auto& fa_s = fa_net->stages[sl.fa_st];
        const size_t mask_bytes = size_t(sl.mq) * sl.mk * mask_elem;
        bm_tensor_t fa_ins[4] = {
            make_t(view_mem(pf_q_buf, size_t(sl.off) * 4096 * 2, size_t(sl.mq) * 4096 * 2),
                   fa_net->input_dtypes[0], fa_s.input_shapes[0]),
            make_t(view_mem(hk_buf[s], 0, size_t(sl.mk) * kKvRowBytes),
                   fa_net->input_dtypes[1], fa_s.input_shapes[1]),
            make_t(view_mem(hv_buf[s], 0, size_t(sl.mk) * kKvRowBytes),
                   fa_net->input_dtypes[2], fa_s.input_shapes[2]),
            make_t(view_mem(pf_fa_mask_buf, si * pf_fa_mask_stride, mask_bytes),
                   fa_net->input_dtypes[3], fa_s.input_shapes[3]),
        };
        bm_tensor_t fa_out = make_t(view_mem(pf_fa_out_buf, size_t(sl.off) * 4096 * 2, size_t(sl.mq) * 4096 * 2),
                                    fa_net->output_dtypes[0], fa_s.output_shapes[0]);
        if (!launch(fa_net, fa_ins, &fa_out)) return false;
      }
    } else {
      fa_mask_cache_mode = 0;
      for (size_t si = 0; si < fa_slices.size(); ++si) {
        const auto& sl = fa_slices[si];
        const auto& fa_s = fa_net->stages[sl.fa_st];
        if (si > 0 && plan_.sync(dev) != BM_SUCCESS) return false;
        fill_causal_mask(pf_fa_mask_vaddr, sl.off, sl.mq, sl.mk, sl.slice_valid);
        cpu_dsb_sy();
        const size_t mask_bytes = size_t(sl.mq) * sl.mk * mask_elem;
        bm_tensor_t fa_ins[4] = {
            make_t(view_mem(pf_q_buf, size_t(sl.off) * 4096 * 2, size_t(sl.mq) * 4096 * 2),
                   fa_net->input_dtypes[0], fa_s.input_shapes[0]),
            make_t(view_mem(hk_buf[s], 0, size_t(sl.mk) * kKvRowBytes),
                   fa_net->input_dtypes[1], fa_s.input_shapes[1]),
            make_t(view_mem(hv_buf[s], 0, size_t(sl.mk) * kKvRowBytes),
                   fa_net->input_dtypes[2], fa_s.input_shapes[2]),
            make_t(view_mem(pf_fa_mask_buf, 0, mask_bytes),
                   fa_net->input_dtypes[3], fa_s.input_shapes[3]),
        };
        bm_tensor_t fa_out = make_t(view_mem(pf_fa_out_buf, size_t(sl.off) * 4096 * 2, size_t(sl.mq) * 4096 * 2),
                                    fa_net->output_dtypes[0], fa_s.output_shapes[0]);
        if (!launch(fa_net, fa_ins, &fa_out)) return false;
      }
    }
    if (profile_ops) {
      if (plan_.sync(dev) != BM_SUCCESS) return false;
      prof_pf_fa_us += (now_us() - t_fa0);
    }

    // 3) Post-FA: decoupled mid + MoE (strictly [0..vL)), OR legacy monolithic post-FA
    if (use_decoupled_pf) {
      const double t_m0 = profile_ops ? now_us() : 0.0;
      const int alid = s * 4 + 3;
      const auto* mnet = pf_mid_net[alid];
      const auto& mst = mnet->stages[pf_st];
      const bool idx_is_32 = (mnet->output_dtypes[3] == BM_INT32 || mnet->output_dtypes[3] == BM_FLOAT32);
      bm_tensor_t mins[4] = {
          make_t(res_in, mnet->input_dtypes[0], mst.input_shapes[0]),
          make_t(view_mem(pf_fa_out_buf, 0, size_t(L) * 4096 * 2), mnet->input_dtypes[1], mst.input_shapes[1]),
          make_t(view_mem(pf_gate_buf, 0, size_t(L) * 4096 * 2), mnet->input_dtypes[2], mst.input_shapes[2]),
          make_t(view_mem(pf_ainj_buf, 0, size_t(L) * 4 * 2), mnet->input_dtypes[3], mst.input_shapes[3]),
      };
      // Write res_shared into dedicated pf_res_shared_buf (zero input/output aliasing!)
      bm_device_mem_t res_shared_view = view_mem(pf_res_shared_buf, 0, size_t(L) * kResDim * 2);
      bm_tensor_t mouts[5] = {
          make_t(res_shared_view, mnet->output_dtypes[0], mst.output_shapes[0]),
          make_t(view_mem(pf_mm_buf, 0, size_t(L) * kHidden * 2), mnet->output_dtypes[1], mst.output_shapes[1]),
          make_t(view_mem(pf_minj_buf, 0, size_t(L) * 4 * 2), mnet->output_dtypes[2], mst.output_shapes[2]),
          make_t(view_mem(pf_tk_idx_buf, 0, size_t(L) * 8 * (idx_is_32 ? 4u : 2u)), mnet->output_dtypes[3], mst.output_shapes[3]),
          make_t(view_mem(pf_tk_w_buf, 0, size_t(L) * 8 * ((mnet->output_dtypes[4] == BM_FLOAT32) ? 4u : 2u)), mnet->output_dtypes[4], mst.output_shapes[4]),
      };
      if (!launch(mnet, mins, mouts)) return false;
      if (profile_ops) {
        if (plan_.sync(dev) != BM_SUCCESS) return false;
        prof_pf_mid_us += (now_us() - t_m0);
      }
      return launch_pf_moe_and_add(alid, pf_st, L, vL, res_shared_view, res_out);
    }
    {
      const auto* net = pf_attn_post_net[s];
      const auto& st = net->stages[pf_st];
      bm_tensor_t ins[4] = {
          make_t(res_in, net->input_dtypes[0], st.input_shapes[0]),
          make_t(view_mem(pf_fa_out_buf, 0, size_t(L) * 4096 * 2), net->input_dtypes[1], st.input_shapes[1]),
          make_t(view_mem(pf_gate_buf, 0, size_t(L) * 4096 * 2), net->input_dtypes[2], st.input_shapes[2]),
          make_t(view_mem(pf_ainj_buf, 0, size_t(L) * 4 * 2), net->input_dtypes[3], st.input_shapes[3]),
      };
      bm_tensor_t out0 = make_t(res_out, net->output_dtypes[0], st.output_shapes[0]);
      if (!launch(net, ins, &out0)) return false;
    }
    return true;
  }

  // O5-2: Cross-boundary causal -> QSA async PLE double-buffering state (fixes cold 4K stall).
  // Owned on stack in append(), launched on the last causal chunk into alternate pf_ple_buf bank,
  // and consumed with 0 ms wait by Chunk 0 of prefill_chunk_batched_qsa.
  struct CrossPrefetchState {
    std::vector<int32_t> wins;
    int target_vL = 0;
    int bank_idx = 1;
    bool active = false;
    bool ok = true;
    BatchPleDelta delta{};
    std::thread th;
    ~CrossPrefetchState() {
      if (th.joinable()) th.join();
    }
  };

  // Batched static Prefill for causal region (pos + L <= 2051), using 1D DP planner over
  // supported pf_lens (4, 16, 64, 256, 512, 1024, 2048) with Pad Single-Chunk + MoE Skip-Padding.
  // Supports both host (full DDR) and emmc_direct (async double-buffered LBA-sorted PLE + Layer-0 overlap).
  bool prefill_chunk_batched_causal(const int32_t* token_ids, int count,
                                    const int32_t* patches, const float* image_embeds, int num_image_embeds,
                                    int* img_cursor, bool compute_logits, int* out_next, float* out_logits,
                                    int* out_done, CrossPrefetchState* cross_out = nullptr) {
    *out_done = 0;
    if (!use_batched_prefill || pf_lens.empty() || count < pf_lens.front()) return true;
    FgBusyGuard fg_guard(this);
    wait_spec_idle();
    if (qsa_slot_any_valid) invalidate_qsa_slot_cache();

    const bool direct_mode = (ple_mem_mode == PleMemMode::EmmcDirect);
    int chunk_limit = pf_max_len;
    if (direct_mode && prefill_async_enabled) {
      const char* ec_env = std::getenv("CV_Q4F_PF_EMMC_CHUNK");
      if (ec_env && ec_env[0]) {
        const int v = std::atoi(ec_env);
        if (v >= pf_lens.front()) chunk_limit = std::min(chunk_limit, v);
      }
    }

    const std::vector<PfChunk> chunk_plan = plan_pf_chunks(count, length, chunk_limit, /*is_qsa=*/false);
    if (chunk_plan.empty()) return true;

    int total_batched = 0;
    for (const auto& c : chunk_plan) total_batched += c.valid_L;
    const int rem = count - total_batched;
    const bool async_double_buf = (direct_mode && prefill_async_enabled && chunk_plan.size() > 1);
    std::vector<int32_t> all_ple_wins;
    if (direct_mode) {
      all_ple_wins.resize(size_t(total_batched) * 3);
      int32_t sim_prev0 = ple_prev[0];
      int32_t sim_prev1 = ple_prev[1];
      for (int i = 0; i < total_batched; ++i) {
        const int32_t t = token_ids[i];
        if (t < 0 || t >= kVocab) return false;
        all_ple_wins[size_t(i) * 3 + 0] = t;
        all_ple_wins[size_t(i) * 3 + 1] = sim_prev1;
        all_ple_wins[size_t(i) * 3 + 2] = sim_prev0;
        if (t == eos_id) {
          sim_prev0 = eos_id;
          sim_prev1 = eos_id;
        } else {
          sim_prev0 = sim_prev1;
          sim_prev1 = t;
        }
      }
    }

    std::thread bg_pf_th;
    bool bg_pf_active = false;
    bool bg_pf_ok = true;
    BatchPleDelta bg_pf_delta{};
    int bg_pf_n = 0;
    struct BgJoinGuard {
      std::thread* th;
      ~BgJoinGuard() {
        if (th && th->joinable()) th->join();
      }
    } bg_guard{&bg_pf_th};

    int done = 0;
    for (size_t ci = 0; ci < chunk_plan.size(); ++ci) {
      const int vL = chunk_plan[ci].valid_L;
      const int L = chunk_plan[ci].pad_L;
      const int pf_st = pick_pf_len_stage(L);
      if (pf_st < 0) return false;
      const bool is_last_chunk = (ci + 1 == chunk_plan.size());
      const bool emit_logits_here = (is_last_chunk && rem == 0 && compute_logits);
      const int ple_bank_idx = async_double_buf ? int(ci & 1u) : 0;

      if (profile) reset_pf_prof();
      const double t0 = profile ? now_us() : 0.0;

      // 1) Precompute sequential PLE windows, image indices, and packed contiguous M-RoPE for strictly vL tokens
      std::vector<int32_t> ple_wins(size_t(vL) * 3);
      std::vector<int> img_row_idx(size_t(vL), -1);
      uint16_t* cos_p = static_cast<uint16_t*>(pf_cos_packed_vaddr);
      uint16_t* sin_p = static_cast<uint16_t*>(pf_sin_packed_vaddr);
      for (int i = 0; i < vL; ++i) {
        const int32_t t = token_ids[done + i];
        if (t < 0 || t >= kVocab) return false;
        const int32_t prev_t = ple_prev[1];
        const int32_t older_t = ple_prev[0];
        ple_wins[size_t(i) * 3 + 0] = t;
        ple_wins[size_t(i) * 3 + 1] = prev_t;
        ple_wins[size_t(i) * 3 + 2] = older_t;
        if (t == eos_id) {
          ple_prev[0] = eos_id;
          ple_prev[1] = eos_id;
        } else {
          ple_prev[0] = ple_prev[1];
          ple_prev[1] = t;
          session_trans.record(older_t == eos_id ? -1 : older_t, prev_t == eos_id ? -1 : prev_t, t);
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
        std::memcpy(cos_p + size_t(i) * kRopeDim, c_bf, kRopeDim * 2);
        std::memcpy(sin_p + size_t(i) * kRopeDim, s_bf, kRopeDim * 2);
      }

      // 2) CPU PLE + Embed lookup strictly for vL tokens into WC mmap pf_ple_buf & pf_res_buf
      // O5-1: Layer 0 (lid==0) does NOT consume ple_emb (only lid==1 does!). When Chunk 0 runs in
      // emmc_direct mode, unpack embed_w8 immediately, launch Layer 0 on TPU, and overlap Chunk 0 PLE
      // eMMC reads with Layer 0 (~105 ms hidden!), joining strictly before Layer 1 (lid==1).
      uint16_t* pf_res_p = static_cast<uint16_t*>(pf_res_vaddr);
      uint16_t* pf_ple_p = static_cast<uint16_t*>(pf_ple_vaddr[ple_bank_idx]);
      BatchPleDelta l0_ple_delta{};
      bool l0_ple_ok = true;
      bool l0_ple_active = false;
      std::thread l0_ple_th;
      BgJoinGuard l0_guard{&l0_ple_th};

      if (direct_mode) {
        const bool do_l0_overlap = (!bg_pf_active && prefill_async_enabled && l0_ple_overlap_enabled);
        if (bg_pf_active) {
          if (bg_pf_th.joinable()) bg_pf_th.join();
          bg_pf_active = false;
          if (!bg_pf_ok) return false;
          merge_batch_ple_delta(bg_pf_delta, bg_pf_n);
        } else if (!do_l0_overlap) {
          BatchPleDelta d{};
          if (!fill_ple_batch_direct(ple_wins.data(), vL, pf_ple_p, fg_ple_io, &d)) return false;
          merge_batch_ple_delta(d, vL);
        }
        uint16_t tmp_emb[kHidden];
        for (int i = 0; i < vL; ++i) {
          if (img_row_idx[i] >= 0) {
            const float* row_f = image_embeds + size_t(img_row_idx[i]) * kHidden;
            for (int k = 0; k < kHidden; ++k) tmp_emb[k] = f32_to_bf16(row_f[k]);
          } else {
            const int32_t t = token_ids[done + i];
            embed.lookup_bf16(t, tmp_emb);
          }
          tile4_row_bf16(pf_res_p + size_t(i) * kResDim, tmp_emb);
        }
        if (do_l0_overlap) {
          l0_ple_active = true;
          l0_ple_ok = true;
          l0_ple_delta = BatchPleDelta{};
          const int32_t* pw_ptr = ple_wins.data();
          l0_ple_th = std::thread([this, pw_ptr, vL, pf_ple_p, &l0_ple_ok, &l0_ple_delta]() {
            l0_ple_ok = fill_ple_batch_direct(pw_ptr, vL, pf_ple_p, fg_ple_io, &l0_ple_delta);
          });
        }
      } else {
        const double t_pf_ple0 = now_us();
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
              embed.lookup_bf16(t, tmp_emb);
            }
            tile4_row_bf16(pf_res_p + size_t(i) * kResDim, tmp_emb);
          }
        };
        const int n_threads = std::min(4, std::max(1, vL / 16));
        if (n_threads <= 1) {
          worker(0, vL);
        } else {
          std::vector<std::thread> pool;
          pool.reserve(size_t(n_threads - 1));
          const int step = (vL + n_threads - 1) / n_threads;
          for (int ti = 1; ti < n_threads; ++ti) {
            int lo = ti * step;
            int hi = std::min(vL, lo + step);
            if (lo < hi) pool.emplace_back(worker, lo, hi);
          }
          worker(0, std::min(vL, step));
          for (auto& th : pool) th.join();
        }
        ple_stats.last_prefill_ple_us = now_us() - t_pf_ple0;
        ple_stats.prefill_tokens += static_cast<uint64_t>(vL);
        const uint64_t tot_lk = static_cast<uint64_t>(vL) * ple_hdr.num_heads;
        ple_stats.lookups += tot_lk;
        ple_stats.hits += tot_lk;
        ple_stats.bigram_lookups += tot_lk / 2u;
        ple_stats.bigram_hits += tot_lk / 2u;
        ple_stats.trigram_lookups += tot_lk / 2u;
        ple_stats.trigram_hits += tot_lk / 2u;
      }
      // Zero-pad tail rows [vL .. L) for clean finite inputs on padded single-chunk runs (0 eMMC reads!)
      if (vL < L) {
        const size_t pad_rows = size_t(L - vL);
        std::memset(pf_res_p + size_t(vL) * kResDim, 0, pad_rows * kResDim * 2);
        if (!l0_ple_active) {
          std::memset(pf_ple_p + size_t(vL) * kHidden, 0, pad_rows * kHidden * 2);
        }
        std::memset(cos_p + size_t(vL) * kRopeDim, 0, pad_rows * kRopeDim * 2);
        std::memset(sin_p + size_t(vL) * kRopeDim, 0, pad_rows * kRopeDim * 2);
      }
      cpu_dsb_sy();

      const double t1 = profile ? now_us() : 0.0;

      auto kick_next_chunk_ple = [&]() {
        if (async_double_buf && !is_last_chunk) {
          const int next_done = done + vL;
          const int next_vL = chunk_plan[ci + 1].valid_L;
          const int next_bank = 1 - ple_bank_idx;
          const int32_t* next_wins = all_ple_wins.data() + size_t(next_done) * 3;
          uint16_t* next_dst = static_cast<uint16_t*>(pf_ple_vaddr[next_bank]);
          bg_pf_ok = true;
          bg_pf_delta = BatchPleDelta{};
          bg_pf_n = next_vL;
          bg_pf_active = true;
          bg_pf_th = std::thread([this, next_wins, next_vL, next_dst, &bg_pf_ok, &bg_pf_delta]() {
            bg_pf_ok = fill_ple_batch_direct(next_wins, next_vL, next_dst, bg_ple_io, &bg_pf_delta);
          });
        } else if (direct_mode && prefill_async_enabled && is_last_chunk && rem == 0 &&
                   cross_out && cross_out->target_vL > 0 && !cross_out->active) {
          // O5-2: Launch cross-boundary prefetch for Chunk 0 of prefill_chunk_batched_qsa!
          cross_out->bank_idx = 1 - ple_bank_idx;
          cross_out->ok = true;
          cross_out->delta = BatchPleDelta{};
          cross_out->active = true;
          const int32_t* cw = cross_out->wins.data();
          const int cn = cross_out->target_vL;
          uint16_t* cdst = static_cast<uint16_t*>(pf_ple_vaddr[cross_out->bank_idx]);
          cross_out->th = std::thread([this, cw, cn, cdst, cross_out]() {
            cross_out->ok = fill_ple_batch_direct(cw, cn, cdst, bg_ple_io, &cross_out->delta);
          });
        }
      };

      // If Chunk ci PLE is already ready (not overlapping with Layer 0), launch next-chunk prefetch now.
      if (!l0_ple_active) {
        kick_next_chunk_ple();
      }

      // 3) Run 40 batched layers (10 stages x (3 linear + 1 full-attn))
      const int cb_in = conv_bank;
      const int cb_out = 1 - conv_bank;
      const int pb_in = ple_bank;
      const int pb_out = 1 - ple_bank;
      bm_device_mem_t res_cur = view_mem(pf_res_buf, 0, size_t(L) * kResDim * 2);
      bm_device_mem_t res_alt = view_mem(pf_res_buf2, 0, size_t(L) * kResDim * 2);
      bm_device_mem_t ple_m = view_mem(pf_ple_buf[ple_bank_idx], 0, size_t(L) * kHidden * 2);

      for (int s = 0; s < kNumStages; ++s) {
        for (int j = 0; j < kLinearPerStage; ++j) {
          const int lid = s * 4 + j;
          if (lid == 1 && l0_ple_active) {
            // Join Chunk 0 PLE read strictly before Layer 1 consumes ple_m, then start next-chunk prefetch
            // so cmdq_en=0 eMMC never sees concurrent foreground/background reads.
            if (l0_ple_th.joinable()) l0_ple_th.join();
            l0_ple_active = false;
            if (!l0_ple_ok) return false;
            merge_batch_ple_delta(l0_ple_delta, vL);
            if (vL < L) {
              std::memset(pf_ple_p + size_t(vL) * kHidden, 0, size_t(L - vL) * kHidden * 2);
            }
            cpu_dsb_sy();
            kick_next_chunk_ple();
          }
          if (!launch_pf_lin_layer(lid, pf_st, vL, res_cur, res_alt, ple_m, cb_in, cb_out, pb_in, pb_out)) {
            return false;
          }
          std::swap(res_cur, res_alt);
        }
        if (length == 0 && !use_decoupled_pf) {
          if (!launch_pf_attn_cold(s, pf_st, L, res_cur, res_alt)) return false;
        } else {
          if (!launch_pf_attn_warm_causal(s, pf_st, length, L, vL, res_cur, res_alt)) return false;
        }
        std::swap(res_cur, res_alt);
        // Sync per stage (4-6 launches <= 16-slot hwq; also protects pf_fa_mask_vaddr between stages)
        if (!sync_dev()) return false;
      }

      if (emit_logits_here) {
        const double tlm0 = profile ? now_us() : 0.0;
        bm_device_mem_t last_res = view_mem(res_cur, size_t(vL - 1) * kResDim * 2, kResDim * 2);
        if (!launch_lm_head(last_res) || !sync_dev()) return false;
        if (profile) prof_pf_lm_us += (now_us() - tlm0);
      }

      conv_bank = cb_out;
      ple_bank = pb_out;
      length += vL;
      done += vL;

      if (profile) {
        const double t2 = now_us();
        std::fprintf(stderr,
                     "[q4f-prof] batched_pf valid_L=%d pad_L=%d pos=%d mode=%s front_ms=%.2f tpu_ms=%.2f tot_ms=%.2f | "
                     "ops(pre=%.2f gdn=%.2f tail=%.2f attn_pre=%.2f fa=%.2f mid=%.2f hc=%.2f lm=%.2f ms) | "
                     "moe(calls=%d waves=%d 12x=%d 8x=%d 4x=%d 2x=%d 1x=%d sync_mid=%.2f inv_mid=%.2f plan=%.2f g0=%.2f "
                     "pipe_sync=%.2f pipe_cpu=%.2f scat_last=%.2f cvt=%.2f ms)\n",
                     vL, L, length - vL, (length - vL == 0) ? "cold" : "warm",
                     (t1 - t0) / 1e3, (t2 - t1) / 1e3, (t2 - t0) / 1e3,
                     prof_pf_pre_us / 1e3, prof_pf_gdn_us / 1e3, prof_pf_tail_us / 1e3,
                     prof_pf_attn_pre_us / 1e3, prof_pf_fa_us / 1e3, prof_pf_mid_us / 1e3,
                     prof_pf_hc_us / 1e3, prof_pf_lm_us / 1e3,
                     prof_moe_calls, prof_moe_waves, prof_moe_12x_jobs, prof_moe_8x_jobs,
                     prof_moe_4x_jobs, prof_moe_2x_jobs, prof_moe_1x_jobs,
                     prof_moe_sync_mid_us / 1e3, prof_moe_inv_mid_us / 1e3, prof_moe_plan_us / 1e3,
                     prof_moe_gather0_us / 1e3, prof_moe_pipe_sync_us / 1e3, prof_moe_pipe_cpu_us / 1e3,
                     prof_moe_scatter_last_us / 1e3, prof_moe_cvt_us / 1e3);
        reset_pf_prof();
      }
    }

    *out_done = done;
    if (rem == 0 && compute_logits) {
      return read_logits_and_argmax(out_next, out_logits);
    }
    return true;
  }

  int pick_qsa_score_stage(int mq, int need_g) const {
    int best = -1;
    int best_g = INT_MAX;
    for (size_t i = 0; i < qsa_score_configs.size(); ++i) {
      if (qsa_score_configs[i].first == mq && qsa_score_configs[i].second >= need_g) {
        if (qsa_score_configs[i].second < best_g) {
          best_g = qsa_score_configs[i].second;
          best = static_cast<int>(i);
        }
      }
    }
    return best;
  }

  // Gate 2: Full-Attention QSA sparse batched prefill for stage `s` at `pos >= 2048` (pos % 4 == 0, valid_L % 4 == 0).
  // Supports Pad Single-Chunk (valid_L <= pad_L): strictly archives valid_L KV/QSA groups, zero-pads partial QSA
  // queries (ReLU(0@k)=0 exact), masks local KV cols >= kQsaBudget + slice_valid, and skips padding in MoE.
  bool launch_pf_attn_qsa(int s, int pf_st, int pos, int pad_L, int valid_L,
                          const float* cos_f32, const float* sin_f32,
                          bm_device_mem_t res_in, bm_device_mem_t res_out) {
    const int L = pad_L;
    const int vL = std::min(valid_L, pad_L);
    if (!has_batched_qsa || (pos % kQsaGroup) != 0 || (vL % kQsaGroup) != 0) return false;
    const int g_init = pos / kQsaGroup;
    const int g_add = vL / kQsaGroup;
    if (g_init < kQsaBudget / kQsaGroup || g_init + g_add > qsa_max_groups) return false;

    const auto* fa_net = pf_fa_net;
    const bool mask_is_f32 = (fa_net->input_dtypes[3] == BM_FLOAT32);
    const uint16_t bf_zero = f32_to_bf16(0.0f);
    const uint16_t bf_neg = f32_to_bf16(-10000.0f);
    const int top_blocks = kQsaBudget / kQsaGroup;  // 512

    auto update_fa_mask_if_needed = [&](int mq, int slice_valid, int mk) {
      if (fa_mask_cache_mode == 2 && fa_mask_q_mq == mq &&
          fa_mask_q_valid == slice_valid && fa_mask_q_mk == mk) {
        return;
      }
      if (mask_is_f32) {
        std::vector<float> neg_row(size_t(mk), -1.0e9f);
        float* mp = static_cast<float*>(pf_fa_mask_vaddr);
        for (int r = 0; r < mq; ++r) {
          float* row = mp + size_t(r) * mk;
          const int lim_local = (r < slice_valid) ? r : -1;
          const int n_zero = std::min(mk, kQsaBudget + lim_local + 1);
          if (n_zero > 0) std::memset(row, 0, size_t(n_zero) * 4u);
          if (n_zero < mk) std::memcpy(row + n_zero, neg_row.data(), size_t(mk - n_zero) * 4u);
        }
      } else {
        std::vector<uint16_t> neg_row(size_t(mk), bf_neg);
        uint16_t* mp = static_cast<uint16_t*>(pf_fa_mask_vaddr);
        for (int r = 0; r < mq; ++r) {
          uint16_t* row = mp + size_t(r) * mk;
          const int lim_local = (r < slice_valid) ? r : -1;
          const int n_zero = std::min(mk, kQsaBudget + lim_local + 1);
          if (n_zero > 0) {
            if (bf_zero == 0) std::memset(row, 0, size_t(n_zero) * 2u);
            else std::fill(row, row + n_zero, bf_zero);
          }
          if (n_zero < mk) std::memcpy(row + n_zero, neg_row.data(), size_t(mk - n_zero) * 2u);
        }
      }
      cpu_dsb_sy();
      fa_mask_cache_mode = 2;
      fa_mask_q_mq = mq;
      fa_mask_q_valid = slice_valid;
      fa_mask_q_mk = mk;
    };

    int max_mq_cap = (qsa_group_batch_len == 256) ? 256 : 64;
    const char* mq_env = std::getenv("CV_Q4F_QSA_FA_MQ");
    if (mq_env && mq_env[0]) {
      const int req_mq = std::atoi(mq_env);
      if (req_mq == 4 || req_mq == 16 || req_mq == 64 || req_mq == 256) {
        max_mq_cap = std::min(max_mq_cap, req_mq);
      }
    }

    auto pick_qsa_slice = [&](int rem, int avail_pad, int g_hist, int* out_mq, int* out_fa_st, int* out_sc_st) -> bool {
      static constexpr int kCands[4] = {4, 16, 64, 256};
      int pad_mq = 0, pad_fa = -1, pad_sc = -1;
      int sub_mq = 0, sub_fa = -1, sub_sc = -1;
      for (int c : kCands) {
        if (c > avail_pad || c > max_mq_cap) continue;
        const int fa_st = pick_pf_fa_exact_mq(c, kQsaBudget + c);
        const int sc_st = pick_qsa_score_stage(c, g_hist);
        if (fa_st < 0 || sc_st < 0) continue;
        if (c >= rem) {
          if (pad_mq == 0 || c < pad_mq) {
            pad_mq = c;
            pad_fa = fa_st;
            pad_sc = sc_st;
          }
        } else {
          if (c > sub_mq) {
            sub_mq = c;
            sub_fa = fa_st;
            sub_sc = sc_st;
          }
        }
      }
      if (pad_mq > 0) {
        *out_mq = pad_mq;
        *out_fa_st = pad_fa;
        *out_sc_st = pad_sc;
        return true;
      }
      if (sub_mq > 0) {
        *out_mq = sub_mq;
        *out_fa_st = sub_fa;
        *out_sc_st = sub_sc;
        return true;
      }
      return false;
    };

    // === O6 ION-Resident 128K QSA Prefill Fast Path ===
    // Zero Host KV copy, zero BF16->FP32 conversion, zero CPU KV gather/flush!
    // Pipelines [qsa_kv_gather(i) + pf_fa(i) + qsa_group(i+1) + qsa_score(i+1)] in ONE 4-launch TPU burst!
    const bool use_ion_qsa_stage = (ion_kv_active && qsa_group_is_bf16 && qsa_score_is_bf16 &&
                                    qsa_kv_gather_net != nullptr &&
                                    g_init + g_add <= ion_kv_groups_cap &&
                                    g_init + g_add <= ion_qsa_keys_cap &&
                                    pick_qsa_kv_gather_stage(ion_kv_groups_cap, top_blocks + 64) >= 0);
    if (use_ion_qsa_stage) {
      const bool is_padded = (vL < L);
      ion_kv_dirty_rows = std::max(ion_kv_dirty_rows, pos + (is_padded ? vL : L));
      if ((vL % kQsaGroup) != 0) {
        if (!ensure_ion_kv_zeroed_upto(pos + vL + kQsaGroup, pos + vL)) return false;
      }
      // 1) Pre-FA: write K/V directly to ion_hk_arch[s][pos:] / ion_hv_arch[s][pos:] (zero copy when exact!)
      {
        const double t0 = profile ? now_us() : 0.0;
        const auto* net = pf_attn_pre_net[s];
        const auto& st = net->stages[pf_st];
        bm_tensor_t ins[3] = {
            make_t(res_in, net->input_dtypes[0], st.input_shapes[0]),
            make_t(view_mem(pf_cos_packed_buf, 0, size_t(L) * kRopeDim * 2), net->input_dtypes[1], st.input_shapes[1]),
            make_t(view_mem(pf_sin_packed_buf, 0, size_t(L) * kRopeDim * 2), net->input_dtypes[2], st.input_shapes[2]),
        };
        bm_device_mem_t k_dst = is_padded ? view_mem(pf_k_tmp_buf, 0, size_t(L) * kKvRowBytes)
                                          : view_mem(ion_hk_arch[s], size_t(pos) * kKvRowBytes, size_t(L) * kKvRowBytes);
        bm_device_mem_t v_dst = is_padded ? view_mem(pf_v_tmp_buf, 0, size_t(L) * kKvRowBytes)
                                          : view_mem(ion_hv_arch[s], size_t(pos) * kKvRowBytes, size_t(L) * kKvRowBytes);
        bm_tensor_t outs[6] = {
            make_t(view_mem(pf_q_buf, 0, size_t(L) * 4096 * 2), net->output_dtypes[0], st.output_shapes[0]),
            make_t(k_dst, net->output_dtypes[1], st.output_shapes[1]),
            make_t(v_dst, net->output_dtypes[2], st.output_shapes[2]),
            make_t(view_mem(pf_gate_buf, 0, size_t(L) * 4096 * 2), net->output_dtypes[3], st.output_shapes[3]),
            make_t(view_mem(pf_ainj_buf, 0, size_t(L) * 4 * 2), net->output_dtypes[4], st.output_shapes[4]),
            make_t(view_mem(pf_mixed_tmp_buf, 0, size_t(L) * kHidden * 2), net->output_dtypes[5], st.output_shapes[5]),
        };
        if (!launch(net, ins, outs)) return false;
        if (is_padded) {
          if (!sync_dev()) return false;
          if (bm_memcpy_d2d_byte(dev, ion_hk_arch[s], size_t(pos) * kKvRowBytes,
                                 pf_k_tmp_buf, 0, size_t(vL) * kKvRowBytes) != BM_SUCCESS ||
              bm_memcpy_d2d_byte(dev, ion_hv_arch[s], size_t(pos) * kKvRowBytes,
                                 pf_v_tmp_buf, 0, size_t(vL) * kKvRowBytes) != BM_SUCCESS) {
            hw_fault = true;
            failed = true;
            return false;
          }
          if (!sync_dev()) return false;
        }
        if (profile) {
          if (!sync_dev()) return false;
          prof_pf_attn_pre_us += (now_us() - t0);
        }
      }

      // 2) Plan QSA slices over [0 .. vL)
      struct IonQsaSlice {
        int off = 0;
        int mq = 0;
        int slice_valid = 0;
        int g_hist = 0;
        int fa_st = -1;
        int sc_st = -1;
        int mk = 0;
        int g_pad = 0;
        bool full256 = false;
      };
      std::vector<IonQsaSlice> slices;
      slices.reserve(size_t((vL + 255) / 256) + 2);
      for (int off = 0; off < vL; ) {
        const int rem = vL - off;
        const int g_hist = (pos + off) / kQsaGroup;
        int mq = 0, fa_st = -1, sc_st = -1;
        if (!pick_qsa_slice(rem, L - off, g_hist, &mq, &fa_st, &sc_st)) return false;
        const int slice_valid = std::min(mq, rem);
        const int g_pad = qsa_score_configs[size_t(sc_st)].second;
        if (g_pad > ion_qsa_keys_cap) {
          std::fprintf(stderr,
                       "[q4f] ion_qsa_keys_cap=%d < g_pad=%d (mq=%d g_hist=%d pos=%d vL=%d)\n",
                       ion_qsa_keys_cap, g_pad, mq, g_hist, pos, vL);
          return false;
        }
        IonQsaSlice sl{};
        sl.off = off;
        sl.mq = mq;
        sl.slice_valid = slice_valid;
        sl.g_hist = g_hist;
        sl.fa_st = fa_st;
        sl.sc_st = sc_st;
        sl.mk = pf_fa_configs[size_t(fa_st)].second;
        sl.g_pad = g_pad;
        sl.full256 = (qsa_group_batch_len == 256 && mq == 256 && slice_valid == 256);
        slices.push_back(sl);
        off += slice_valid;
      }

      auto launch_slice_grp_score_d2d = [&](const IonQsaSlice& sl) -> bool {
        const auto* gnet = qsa_group_net[s];
        const auto* sc_net = qsa_score_net;
        const auto& sc_st = sc_net->stages[sl.sc_st];
        if (!qsa_group_cs_is_bf16) {
          std::memcpy(pf_qsa_cos_vaddr[0], cos_f32 + size_t(sl.off) * kRopeDim,
                      size_t(sl.slice_valid) * kRopeDim * 4u);
          std::memcpy(pf_qsa_sin_vaddr[0], sin_f32 + size_t(sl.off) * kRopeDim,
                      size_t(sl.slice_valid) * kRopeDim * 4u);
          cpu_dsb_sy();
        }
        if (sl.full256) {
          const auto& gst = gnet->stages[1];
          bm_device_mem_t cos_m = qsa_group_cs_is_bf16
                                      ? view_mem(pf_cos_packed_buf, size_t(sl.off) * kRopeDim * 2u, 256u * kRopeDim * 2u)
                                      : view_mem(pf_qsa_cos_buf[0], 0, 256u * kRopeDim * 4u);
          bm_device_mem_t sin_m = qsa_group_cs_is_bf16
                                      ? view_mem(pf_sin_packed_buf, size_t(sl.off) * kRopeDim * 2u, 256u * kRopeDim * 2u)
                                      : view_mem(pf_qsa_sin_buf[0], 0, 256u * kRopeDim * 4u);
          bm_tensor_t gins[3] = {
              make_t(view_mem(pf_mixed_tmp_buf, size_t(sl.off) * kHidden * 2u, 256u * kHidden * 2u),
                     gnet->input_dtypes[0], gst.input_shapes[0]),
              make_t(cos_m, gnet->input_dtypes[1], gst.input_shapes[1]),
              make_t(sin_m, gnet->input_dtypes[2], gst.input_shapes[2]),
          };
          bm_tensor_t gouts[2] = {
              make_t(view_mem(pf_qsa_q_buf, 0, 256u * 4u * 128u * 2u), gnet->output_dtypes[0], gst.output_shapes[0]),
              make_t(view_mem(ion_qsa_keys[s], size_t(sl.g_hist) * 128u * 2u, 64u * 128u * 2u),
                     gnet->output_dtypes[1], gst.output_shapes[1]),
          };
          if (!launch(gnet, gins, gouts)) return false;
        } else {
          // Tail slice (< 256 real tokens): Stage-0 N=4 D2D directly on TPU + zero-fill [slice_valid .. mq)
          const auto& gst = gnet->stages[0];
          int queued = 0;
          for (int sub = 0; sub < sl.slice_valid; sub += kQsaGroup) {
            bm_device_mem_t cos_m =
                qsa_group_cs_is_bf16
                    ? view_mem(pf_cos_packed_buf, size_t(sl.off + sub) * kRopeDim * 2u, 4u * kRopeDim * 2u)
                    : view_mem(pf_qsa_cos_buf[0], size_t(sub) * kRopeDim * 4u, 4u * kRopeDim * 4u);
            bm_device_mem_t sin_m =
                qsa_group_cs_is_bf16
                    ? view_mem(pf_sin_packed_buf, size_t(sl.off + sub) * kRopeDim * 2u, 4u * kRopeDim * 2u)
                    : view_mem(pf_qsa_sin_buf[0], size_t(sub) * kRopeDim * 4u, 4u * kRopeDim * 4u);
            bm_tensor_t gins[3] = {
                make_t(view_mem(pf_mixed_tmp_buf, size_t(sl.off + sub) * kHidden * 2u, 4u * kHidden * 2u),
                       gnet->input_dtypes[0], gst.input_shapes[0]),
                make_t(cos_m, gnet->input_dtypes[1], gst.input_shapes[1]),
                make_t(sin_m, gnet->input_dtypes[2], gst.input_shapes[2]),
            };
            bm_tensor_t gouts[2] = {
                make_t(view_mem(pf_qsa_q_buf, size_t(sub) * 4u * 128u * 2u, 4u * 4u * 128u * 2u),
                       gnet->output_dtypes[0], gst.output_shapes[0]),
                make_t(view_mem(ion_qsa_keys[s], size_t(sl.g_hist + sub / kQsaGroup) * 128u * 2u, 128u * 2u),
                       gnet->output_dtypes[1], gst.output_shapes[1]),
            };
            if (!launch(gnet, gins, gouts)) return false;
            if ((++queued & 7) == 0 && plan_.sync(dev) != BM_SUCCESS) return false;
          }
          if (sl.slice_valid < sl.mq) {
            if (plan_.sync(dev) != BM_SUCCESS) return false;
            const size_t z_off = size_t(sl.slice_valid) * 4u * 128u * 2u;
            const size_t z_len = size_t(sl.mq - sl.slice_valid) * 4u * 128u * 2u;
            std::vector<uint8_t> zq(z_len, 0);
            if (bm_memcpy_s2d_partial(dev, view_mem(pf_qsa_q_buf, z_off, z_len), zq.data(),
                                      static_cast<unsigned int>(z_len)) != BM_SUCCESS) {
              return false;
            }
          }
        }
        bm_tensor_t sins[2] = {
            make_t(view_mem(pf_qsa_q_buf, 0, size_t(sl.mq) * 4u * 128u * 2u),
                   sc_net->input_dtypes[0], sc_st.input_shapes[0]),
            make_t(view_mem(ion_qsa_keys[s], 0, size_t(sl.g_pad) * 128u * 2u),
                   sc_net->input_dtypes[1], sc_st.input_shapes[1]),
        };
        const size_t sc_elem_b = qsa_score_output_is_bf16 ? 2u : 4u;
        bm_tensor_t sout = make_t(view_mem(pf_qsa_scores_buf, 0, size_t(sl.g_pad) * sc_elem_b),
                                  sc_net->output_dtypes[0], sc_st.output_shapes[0]);
        return launch(sc_net, sins, &sout);
      };

      int32_t idx_576[kQsaTopGroups + 64];
      auto stage_idx576_from_scores = [&](const IonQsaSlice& sl) -> bool {
        const double tga0 = profile ? now_us() : 0.0;
        const size_t sc_elem_b = qsa_score_output_is_bf16 ? 2u : 4u;
        const size_t inv_b = std::min<size_t>(pf_qsa_scores_buf.size, align_64(size_t(sl.g_hist) * sc_elem_b));
        if (bm_mem_invalidate_partial_device_mem(dev, &pf_qsa_scores_buf, 0,
                                                 static_cast<unsigned int>(inv_b)) != BM_SUCCESS) {
          return false;
        }
        if (qsa_score_output_is_bf16) {
          fast_top_k_sorted_bf16(static_cast<const uint16_t*>(pf_qsa_scores_vaddr), sl.g_hist, top_blocks, idx_576);
        } else {
          fast_top_k_sorted(static_cast<const float*>(pf_qsa_scores_vaddr), sl.g_hist, top_blocks, idx_576);
        }
        const int g_slice = sl.slice_valid / kQsaGroup;
        for (int i = 0; i < 64; ++i) {
          idx_576[top_blocks + i] = (i < g_slice) ? (sl.g_hist + i) : 0;
        }
        std::memcpy(qsa_kv_idx_vaddr, idx_576, sizeof(idx_576));
        update_fa_mask_if_needed(sl.mq, sl.slice_valid, sl.mk);
        cpu_dsb_sy();
        if (profile) prof_pf_qsa_gath_us += (now_us() - tga0);
        return true;
      };

      // 3) Pipelined slice loop:
      //    Burst 0: qsa_group(0) + qsa_score(0) -> sync
      //    Burst i: qsa_kv_gather(i, N=576) + pf_fa(i) [+ qsa_group(i+1) + qsa_score(i+1) if full256] -> sync!
      if (!slices.empty()) {
        {
          const double ts0 = profile ? now_us() : 0.0;
          if (!launch_slice_grp_score_d2d(slices[0]) || !sync_dev()) return false;
          if (profile) prof_pf_qsa_sc_us += (now_us() - ts0);
        }
        for (size_t si = 0; si < slices.size(); ++si) {
          const auto& sl = slices[si];
          if (!stage_idx576_from_scores(sl)) return false;
          const auto& fa_s = fa_net->stages[sl.fa_st];
          const double tfa0 = profile ? now_us() : 0.0;
          if (!launch_qsa_kv_gather(s, s, top_blocks + 64, qsa_kv_idx_buf)) return false;
          bm_tensor_t fa_ins[4] = {
              make_t(view_mem(pf_q_buf, size_t(sl.off) * 4096 * 2u, size_t(sl.mq) * 4096 * 2u),
                     fa_net->input_dtypes[0], fa_s.input_shapes[0]),
              make_t(view_mem(hk_buf[s], 0, size_t(sl.mk) * kKvRowBytes),
                     fa_net->input_dtypes[1], fa_s.input_shapes[1]),
              make_t(view_mem(hv_buf[s], 0, size_t(sl.mk) * kKvRowBytes),
                     fa_net->input_dtypes[2], fa_s.input_shapes[2]),
              make_t(view_mem(pf_fa_mask_buf, 0, size_t(sl.mq) * sl.mk * (mask_is_f32 ? 4u : 2u)),
                     fa_net->input_dtypes[3], fa_s.input_shapes[3]),
          };
          bm_tensor_t fa_out = make_t(view_mem(pf_fa_out_buf, size_t(sl.off) * 4096 * 2u, size_t(sl.mq) * 4096 * 2u),
                                      fa_net->output_dtypes[0], fa_s.output_shapes[0]);
          if (!launch(fa_net, fa_ins, &fa_out)) return false;

          const bool pipe_next = (si + 1 < slices.size() && slices[si + 1].full256);
          if (pipe_next) {
            if (!launch_slice_grp_score_d2d(slices[si + 1])) return false;
          }
          if (!sync_dev()) return false;
          if (profile) prof_pf_fa_us += (now_us() - tfa0);

          if (si + 1 < slices.size() && !pipe_next) {
            const double ts0 = profile ? now_us() : 0.0;
            if (!launch_slice_grp_score_d2d(slices[si + 1]) || !sync_dev()) return false;
            if (profile) prof_pf_qsa_sc_us += (now_us() - ts0);
          }
        }
      }

      // 4) Post-FA at full batch pad_L -> res_out (with MoE strictly over [0..vL))
      if (use_decoupled_pf) {
        const double tm0 = profile_ops ? now_us() : 0.0;
        const int alid = s * 4 + 3;
        const auto* mnet = pf_mid_net[alid];
        const auto& mst = mnet->stages[pf_st];
        const bool idx_is_32 = (mnet->output_dtypes[3] == BM_INT32 || mnet->output_dtypes[3] == BM_FLOAT32);
        bm_tensor_t mins[4] = {
            make_t(res_in, mnet->input_dtypes[0], mst.input_shapes[0]),
            make_t(view_mem(pf_fa_out_buf, 0, size_t(L) * 4096 * 2), mnet->input_dtypes[1], mst.input_shapes[1]),
            make_t(view_mem(pf_gate_buf, 0, size_t(L) * 4096 * 2), mnet->input_dtypes[2], mst.input_shapes[2]),
            make_t(view_mem(pf_ainj_buf, 0, size_t(L) * 4 * 2), mnet->input_dtypes[3], mst.input_shapes[3]),
        };
        bm_device_mem_t res_shared_view = view_mem(pf_res_shared_buf, 0, size_t(L) * kResDim * 2);
        bm_tensor_t mouts[5] = {
            make_t(res_shared_view, mnet->output_dtypes[0], mst.output_shapes[0]),
            make_t(view_mem(pf_mm_buf, 0, size_t(L) * kHidden * 2), mnet->output_dtypes[1], mst.output_shapes[1]),
            make_t(view_mem(pf_minj_buf, 0, size_t(L) * 4 * 2), mnet->output_dtypes[2], mst.output_shapes[2]),
            make_t(view_mem(pf_tk_idx_buf, 0, size_t(L) * 8 * (idx_is_32 ? 4u : 2u)), mnet->output_dtypes[3], mst.output_shapes[3]),
            make_t(view_mem(pf_tk_w_buf, 0, size_t(L) * 8 * ((mnet->output_dtypes[4] == BM_FLOAT32) ? 4u : 2u)), mnet->output_dtypes[4], mst.output_shapes[4]),
        };
        if (!launch(mnet, mins, mouts)) return false;
        if (profile_ops) {
          if (plan_.sync(dev) != BM_SUCCESS) return false;
          prof_pf_mid_us += (now_us() - tm0);
        }
        return launch_pf_moe_and_add(alid, pf_st, L, vL, res_shared_view, res_out);
      }
      {
        const auto* net = pf_attn_post_net[s];
        const auto& st = net->stages[pf_st];
        bm_tensor_t ins[4] = {
            make_t(res_in, net->input_dtypes[0], st.input_shapes[0]),
            make_t(view_mem(pf_fa_out_buf, 0, size_t(L) * 4096 * 2), net->input_dtypes[1], st.input_shapes[1]),
            make_t(view_mem(pf_gate_buf, 0, size_t(L) * 4096 * 2), net->input_dtypes[2], st.input_shapes[2]),
            make_t(view_mem(pf_ainj_buf, 0, size_t(L) * 4 * 2), net->input_dtypes[3], st.input_shapes[3]),
        };
        bm_tensor_t out0 = make_t(res_out, net->output_dtypes[0], st.output_shapes[0]);
        return launch(net, ins, &out0);
      }
    }

    // === 32 GB Host-RAM Fallback / Legacy FP32 QSA Prefill ===
    const size_t k_sel_elem_b = qsa_score_is_bf16 ? 2u : 4u;
    const size_t q_elem_b = qsa_group_is_bf16 ? 2u : 4u;
    // 1) Pre-FA at full batch pad_L -> pf_q_buf, pf_k_tmp_buf, pf_v_tmp_buf, pf_gate_buf, pf_ainj_buf, pf_mixed_tmp_buf
    //    Overlap uploading stage `s` existing compressed keys into qsa_sel_k_vaddr behind pf_attn_pre_net[s] TPU run.
    ensure_qsa_compressed_rows(s, size_t(g_init + g_add));
    {
      const double t0 = profile ? now_us() : 0.0;
      const auto* net = pf_attn_pre_net[s];
      const auto& st = net->stages[pf_st];
      bm_tensor_t ins[3] = {
          make_t(res_in, net->input_dtypes[0], st.input_shapes[0]),
          make_t(view_mem(pf_cos_packed_buf, 0, size_t(L) * kRopeDim * 2), net->input_dtypes[1], st.input_shapes[1]),
          make_t(view_mem(pf_sin_packed_buf, 0, size_t(L) * kRopeDim * 2), net->input_dtypes[2], st.input_shapes[2]),
      };
      bm_tensor_t outs[6] = {
          make_t(view_mem(pf_q_buf, 0, size_t(L) * 4096 * 2), net->output_dtypes[0], st.output_shapes[0]),
          make_t(view_mem(pf_k_tmp_buf, 0, size_t(L) * kKvRowBytes), net->output_dtypes[1], st.output_shapes[1]),
          make_t(view_mem(pf_v_tmp_buf, 0, size_t(L) * kKvRowBytes), net->output_dtypes[2], st.output_shapes[2]),
          make_t(view_mem(pf_gate_buf, 0, size_t(L) * 4096 * 2), net->output_dtypes[3], st.output_shapes[3]),
          make_t(view_mem(pf_ainj_buf, 0, size_t(L) * 4 * 2), net->output_dtypes[4], st.output_shapes[4]),
          make_t(view_mem(pf_mixed_tmp_buf, 0, size_t(L) * kHidden * 2), net->output_dtypes[5], st.output_shapes[5]),
      };
      if (!launch(net, ins, outs)) return false;
      if (qsa_score_is_bf16) {
        std::memcpy(qsa_sel_k_vaddr, qsa_compressed_bf16[s].data(), size_t(g_init) * 128u * 2u);
      } else {
        std::memcpy(qsa_sel_k_vaddr, qsa_compressed[s].data(), size_t(g_init) * 128u * 4u);
      }
      cpu_dsb_sy();
      if (plan_.sync(dev) != BM_SUCCESS) return false;
      if (profile) prof_pf_attn_pre_us += (now_us() - t0);
    }

    // 2) Guardrail B: Defer bulk k/v/mixed[256..vL) invalidate + host KV archive behind qsa_group(0)+score(0)!
    const size_t kv_chunk_bytes = size_t(vL) * kKvRowBytes;
    const size_t mx_chunk_bytes = size_t(vL) * kHidden * 2;
    host_hk[s].ensure_capacity_rows(size_t(pos + vL));
    host_hv[s].ensure_capacity_rows(size_t(pos + vL));
    const size_t mx_head_bytes = (qsa_group_batch_len == 256 && vL >= 256) ? (size_t(256) * kHidden * 2) : mx_chunk_bytes;
    bool archive_deferred = (mx_head_bytes < mx_chunk_bytes);
    if (archive_deferred) {
      if (bm_mem_invalidate_partial_device_mem(dev, &pf_mixed_tmp_buf, 0,
                                               static_cast<unsigned int>(mx_head_bytes)) != BM_SUCCESS) {
        return false;
      }
    }
    auto finish_deferred_archive = [&]() -> bool {
      const size_t mx_rem_off = archive_deferred ? mx_head_bytes : 0u;
      const size_t mx_rem_bytes = mx_chunk_bytes - mx_rem_off;
      if (mx_rem_bytes >= (1u << 20) && pool4.started && pool4.num_threads >= 4) {
        std::atomic<bool> ok_inv{true};
        pool4.run_n(4, [&](int tid, int /*nt*/) {
          if (tid == 0) {
            if (bm_mem_invalidate_partial_device_mem(dev, &pf_k_tmp_buf, 0,
                                                     static_cast<unsigned int>(kv_chunk_bytes)) != BM_SUCCESS) {
              ok_inv.store(false, std::memory_order_relaxed);
              return;
            }
            host_hk[s].write_rows(size_t(pos), pf_k_tmp_vaddr, size_t(vL));
          } else if (tid == 1) {
            if (bm_mem_invalidate_partial_device_mem(dev, &pf_v_tmp_buf, 0,
                                                     static_cast<unsigned int>(kv_chunk_bytes)) != BM_SUCCESS) {
              ok_inv.store(false, std::memory_order_relaxed);
              return;
            }
            host_hv[s].write_rows(size_t(pos), pf_v_tmp_vaddr, size_t(vL));
          } else {
            const size_t half = (mx_rem_bytes / 2u) & ~size_t(4095);
            const size_t off = mx_rem_off + ((tid == 2) ? 0u : half);
            const size_t len = (tid == 2) ? half : (mx_rem_bytes - half);
            if (len > 0 && bm_mem_invalidate_partial_device_mem(dev, &pf_mixed_tmp_buf,
                                                                static_cast<unsigned int>(off),
                                                                static_cast<unsigned int>(len)) != BM_SUCCESS) {
              ok_inv.store(false, std::memory_order_relaxed);
            }
          }
        });
        if (!ok_inv.load(std::memory_order_relaxed)) return false;
      } else {
        if (bm_mem_invalidate_partial_device_mem(dev, &pf_k_tmp_buf, 0, static_cast<unsigned int>(kv_chunk_bytes)) != BM_SUCCESS ||
            bm_mem_invalidate_partial_device_mem(dev, &pf_v_tmp_buf, 0, static_cast<unsigned int>(kv_chunk_bytes)) != BM_SUCCESS ||
            (mx_rem_bytes > 0 &&
             bm_mem_invalidate_partial_device_mem(dev, &pf_mixed_tmp_buf, static_cast<unsigned int>(mx_rem_off),
                                                  static_cast<unsigned int>(mx_rem_bytes)) != BM_SUCCESS)) {
          return false;
        }
        host_hk[s].write_rows(size_t(pos), pf_k_tmp_vaddr, size_t(vL));
        host_hv[s].write_rows(size_t(pos), pf_v_tmp_vaddr, size_t(vL));
      }
      archive_deferred = false;
      return true;
    };
    if (!archive_deferred) {
      if (!finish_deferred_archive()) return false;
    }

    const uint16_t* mixed_p = static_cast<const uint16_t*>(pf_mixed_tmp_vaddr);
    const uint16_t* k_new_p = static_cast<const uint16_t*>(pf_k_tmp_vaddr);
    const uint16_t* v_new_p = static_cast<const uint16_t*>(pf_v_tmp_vaddr);
    int qsa_grp_cached_base = -1;

    // Helper: 8-core FastPool gather of 512 x 4-row blocks + slice_valid local KV rows into target bank_s
    auto gather_slice_into_bank = [&](int bank_s, int off, int mq, int slice_valid, const int32_t* sel_g) -> bool {
      constexpr size_t kBlockBytes = size_t(kQsaGroup) * kKvRowBytes;  // 4096 B
      uint8_t* hk_dst = static_cast<uint8_t*>(hk_vaddr[bank_s]);
      uint8_t* hv_dst = static_cast<uint8_t*>(hv_vaddr[bank_s]);
      auto copy_blocks = [&](int b_lo, int b_hi) {
        for (int bi = b_lo; bi < b_hi; ++bi) {
          const size_t g = static_cast<size_t>(sel_g[bi]);
          const size_t dst_off = size_t(bi) * kBlockBytes;
          std::memcpy(hk_dst + dst_off, host_hk[s].block4_ptr(g), kBlockBytes);
          std::memcpy(hv_dst + dst_off, host_hv[s].block4_ptr(g), kBlockBytes);
        }
      };
      if (pool4.started && pool4.num_threads > 1) {
        pool4.run([&](int tid, int nt) {
          copy_blocks((top_blocks * tid) / nt, (top_blocks * (tid + 1)) / nt);
        });
      } else {
        copy_blocks(0, top_blocks);
      }
      std::memcpy(hk_dst + size_t(kQsaBudget) * kKvRowBytes,
                  reinterpret_cast<const uint8_t*>(k_new_p + size_t(off) * kKvRowElems),
                  size_t(slice_valid) * kKvRowBytes);
      std::memcpy(hv_dst + size_t(kQsaBudget) * kKvRowBytes,
                  reinterpret_cast<const uint8_t*>(v_new_p + size_t(off) * kKvRowElems),
                  size_t(slice_valid) * kKvRowBytes);
      if (slice_valid < mq) {
        const size_t pad_kv_b = size_t(mq - slice_valid) * kKvRowBytes;
        std::memset(hk_dst + size_t(kQsaBudget + slice_valid) * kKvRowBytes, 0, pad_kv_b);
        std::memset(hv_dst + size_t(kQsaBudget + slice_valid) * kKvRowBytes, 0, pad_kv_b);
      }
      const size_t used_kv_bytes = size_t(kQsaBudget + mq) * kKvRowBytes;
      if (used_kv_bytes >= (512u << 10) && pool4.started && pool4.num_threads >= 4) {
        std::atomic<bool> ok_fl{true};
        const size_t half = (used_kv_bytes / 2u) & ~size_t(4095);
        pool4.run_n(4, [&](int tid, int /*nt*/) {
          bm_device_mem_t& buf = (tid < 2) ? hk_buf[bank_s] : hv_buf[bank_s];
          const size_t off = ((tid & 1) == 0) ? 0u : half;
          const size_t len = ((tid & 1) == 0) ? half : (used_kv_bytes - half);
          if (len > 0 && !flush_cached(buf, len, off)) ok_fl.store(false, std::memory_order_relaxed);
        });
        return ok_fl.load(std::memory_order_relaxed);
      }
      return flush_cached(hk_buf[bank_s], used_kv_bytes) && flush_cached(hv_buf[bank_s], used_kv_bytes);
    };

    // 5) Phase A: compute exact top-512 selected groups for all slices [0 .. vL)
    //    Back-to-back TPU FIFO launch (qsa_group -> qwen4_qsa_score) overlapped with:
    //    - Deferred k/v/mixed[256..vL) invalidate + archive (hidden behind slice 0 TPU!)
    //    - Previous slice's nth_element + sort (hidden behind slice i TPU!)
    //    - Next 256-token block's CPU BF16->FP32 prep (hidden behind slice i TPU!)
    //    - Plan 0's 8-core gather into bank 0 (hidden behind the last slice TPU!)
    struct QsaSlicePlan {
      int off = 0;
      int mq = 0;
      int slice_valid = 0;
      int fa_st = -1;
      int mk = 0;
      std::vector<int32_t> sel_groups;
    };
    std::vector<QsaSlicePlan> plans;
    plans.reserve(size_t((vL + 255) / 256) + 2);
    std::vector<float> pending_scores;
    std::vector<uint16_t> pending_scores_bf16;
    int pending_plan_idx = -1;
    int pending_g_hist = 0;
    bool plan0_pre_gathered = false;

    auto finish_pending_topk = [&]() {
      if (pending_plan_idx < 0) return;
      auto& dst = plans[size_t(pending_plan_idx)].sel_groups;
      dst.resize(size_t(top_blocks));
      if (qsa_score_output_is_bf16) {
        fast_top_k_sorted_bf16(pending_scores_bf16.data(), pending_g_hist, top_blocks, dst.data());
      } else {
        fast_top_k_sorted(pending_scores.data(), pending_g_hist, top_blocks, dst.data());
      }
      pending_plan_idx = -1;
    };

    int prepped_blk_base = -1;
    int prepped_bk = 0;
    for (int off = 0; off < vL; ) {
      const int rem = vL - off;
      const int g_hist = (pos + off) / kQsaGroup;
      int mq = 0, fa_st = -1, sc_st = -1;
      if (!pick_qsa_slice(rem, L - off, g_hist, &mq, &fa_st, &sc_st)) return false;
      const int slice_valid = std::min(mq, rem);
      const int g_slice = slice_valid / kQsaGroup;
      const int mk = pf_fa_configs[size_t(fa_st)].second;

      bm_device_mem_t q_slice_dev{};
      bool launched_grp_async = false;
      int async_grp_bk = 0;
      int async_grp_blk_base = -1;
      const int blk_base = (qsa_group_batch_len == 256) ? ((off / 256) * 256) : -1;
      {
        const double tg0 = profile ? now_us() : 0.0;
        if (qsa_group_batch_len == 256 && blk_base + 256 <= vL) {
          if (blk_base != qsa_grp_cached_base) {
            int cur_bk = 0;
            if (prepped_blk_base == blk_base) {
              cur_bk = prepped_bk;
            } else {
              prep_qsa_group_bank(0, mixed_p + size_t(blk_base) * kHidden,
                                  cos_f32 + size_t(blk_base) * kRopeDim,
                                  sin_f32 + size_t(blk_base) * kRopeDim);
              cur_bk = 0;
            }
            if (!launch_qsa_group_bank(s, cur_bk)) return false;
            launched_grp_async = true;
            async_grp_bk = cur_bk;
            async_grp_blk_base = blk_base;
            qsa_grp_cached_base = blk_base;
          }
          q_slice_dev = view_mem(pf_qsa_q_buf, size_t(off - blk_base) * 4u * 128u * q_elem_b,
                                 size_t(mq) * 4u * 128u * q_elem_b);
        } else {
          if (archive_deferred && !finish_deferred_archive()) return false;
          // Tail slice (< 256 real tokens): compute Stage-0 qsa_group (N=4) ONLY on slice_valid real tokens;
          // zero-fill [slice_valid .. mq) so ReLU(0 @ k) = 0 contributes exactly 0 to qwen4_qsa_score!
          std::vector<float> q_host(size_t(mq) * 4 * 128, 0.0f);
          std::vector<float> h4(4 * kHidden);
          for (int sub = 0; sub < slice_valid; sub += kQsaGroup) {
            const uint16_t* msrc = mixed_p + size_t(off + sub) * kHidden;
            for (int i = 0; i < 4 * kHidden; ++i) h4[i] = bf16_to_f32(msrc[i]);
            float* kdst = qsa_compressed[s].data() + size_t(g_hist + sub / kQsaGroup) * 128;
            if (!run_qsa_group(s, h4.data(), cos_f32 + size_t(off + sub) * kRopeDim,
                               sin_f32 + size_t(off + sub) * kRopeDim,
                               q_host.data() + size_t(sub) * 4 * 128, kdst)) {
              return false;
            }
          }
          sync_qsa_compressed_bf16(s, size_t(g_hist), size_t(g_slice));
          if (qsa_score_is_bf16) {
            std::vector<uint16_t> q_bf(q_host.size());
            for (size_t qi = 0; qi < q_host.size(); ++qi) q_bf[qi] = f32_to_bf16(q_host[qi]);
            if (bm_memcpy_s2d_partial(dev, pf_qsa_q_buf, q_bf.data(),
                                      static_cast<unsigned int>(q_bf.size() * 2u)) != BM_SUCCESS) {
              return false;
            }
          } else {
            if (bm_memcpy_s2d_partial(dev, pf_qsa_q_buf, q_host.data(),
                                      static_cast<unsigned int>(q_host.size() * 4u)) != BM_SUCCESS) {
              return false;
            }
          }
          q_slice_dev = view_mem(pf_qsa_q_buf, 0, size_t(mq) * 4u * 128u * k_sel_elem_b);
        }
        if (profile) prof_pf_qsa_grp_us += (now_us() - tg0);
      }

      // Score queries [mq, 4, 128] against keys [G_pad, 128] on TPU (queued directly behind qsa_group!)
      const int g_pad = qsa_score_configs[size_t(sc_st)].second;
      {
        const double ts0 = profile ? now_us() : 0.0;
        const auto* sc_net = qsa_score_net;
        const auto& sst = sc_net->stages[sc_st];
        const size_t sc_elem_b = qsa_score_output_is_bf16 ? 2u : 4u;
        bm_tensor_t ins[2] = {
            make_t(q_slice_dev, sc_net->input_dtypes[0], sst.input_shapes[0]),
            make_t(view_mem(qsa_sel_k_dev, 0, size_t(g_pad) * 128u * k_sel_elem_b), sc_net->input_dtypes[1], sst.input_shapes[1]),
        };
        bm_tensor_t out0 = make_t(view_mem(pf_qsa_scores_buf, 0, size_t(g_pad) * sc_elem_b),
                                  sc_net->output_dtypes[0], sst.output_shapes[0]);
        if (!launch(sc_net, ins, &out0)) return false;

        // Overlap ALL CPU prep behind in-flight TPU qsa_group + qsa_score:
        // 1) Deferred bulk k/v/mixed[256..vL) invalidate + host KV archive (slice 0)
        if (archive_deferred) {
          if (!finish_deferred_archive()) {
            plan_.sync(dev);
            return false;
          }
        }
        // 2) Previous slice's nth_element + sort
        finish_pending_topk();
        // 3) On the final slice (off + slice_valid == vL), pre-gather plans[0] into bank 0 while TPU scores last slice!
        if (use_qsa_pf_overlap && !plan0_pre_gathered && !plans.empty() &&
            !plans[0].sel_groups.empty() && (off + slice_valid >= vL)) {
          if (!gather_slice_into_bank(s, plans[0].off, plans[0].mq, plans[0].slice_valid, plans[0].sel_groups.data())) {
            plan_.sync(dev);
            return false;
          }
          plan0_pre_gathered = true;
        }
        // 4) CPU prep of the NEXT 256-token block into alternate bank
        if (qsa_group_batch_len == 256 && blk_base >= 0 &&
            (off + slice_valid == blk_base + 256) && (blk_base + 512 <= vL)) {
          const int nxt_blk = blk_base + 256;
          const int nxt_bk = launched_grp_async ? (1 - async_grp_bk) : (1 - prepped_bk);
          prep_qsa_group_bank(nxt_bk, mixed_p + size_t(nxt_blk) * kHidden,
                              cos_f32 + size_t(nxt_blk) * kRopeDim,
                              sin_f32 + size_t(nxt_blk) * kRopeDim);
          prepped_blk_base = nxt_blk;
          prepped_bk = nxt_bk;
        }
        if (plan_.sync(dev) != BM_SUCCESS) return false;
        if (launched_grp_async) {
          const size_t g_blk = size_t((pos + async_grp_blk_base) / kQsaGroup);
          const size_t n_blk_g = size_t(qsa_group_batch_len / kQsaGroup);
          if (qsa_group_is_bf16) {
            if (!read_cached(pf_qsa_k_buf[async_grp_bk], pf_qsa_k_vaddr[async_grp_bk],
                             qsa_compressed_bf16[s].data() + g_blk * 128u, n_blk_g * 128u * 2u)) {
              return false;
            }
            const uint16_t* src_b = qsa_compressed_bf16[s].data() + g_blk * 128u;
            float* dst_f = qsa_compressed[s].data() + g_blk * 128u;
            for (size_t k = 0; k < n_blk_g * 128u; ++k) dst_f[k] = bf16_to_f32(src_b[k]);
          } else {
            if (!read_cached(pf_qsa_k_buf[async_grp_bk], pf_qsa_k_vaddr[async_grp_bk],
                             qsa_compressed[s].data() + g_blk * 128u, n_blk_g * 128u * 4u)) {
              return false;
            }
          }
        }
        if (profile) prof_pf_qsa_sc_us += (now_us() - ts0);
      }

      QsaSlicePlan plan;
      plan.off = off;
      plan.mq = mq;
      plan.slice_valid = slice_valid;
      plan.fa_st = fa_st;
      plan.mk = mk;
      plans.push_back(std::move(plan));
      {
        const double tga0 = profile ? now_us() : 0.0;
        const size_t sc_elem_b = qsa_score_output_is_bf16 ? 2u : 4u;
        const size_t inv_b = std::min<size_t>(pf_qsa_scores_buf.size, align_64(size_t(g_hist) * sc_elem_b));
        if (bm_mem_invalidate_partial_device_mem(dev, &pf_qsa_scores_buf, 0,
                                                 static_cast<unsigned int>(inv_b)) != BM_SUCCESS) {
          return false;
        }
        if (qsa_score_output_is_bf16) {
          pending_scores_bf16.resize(size_t(g_hist));
          std::memcpy(pending_scores_bf16.data(), pf_qsa_scores_vaddr, size_t(g_hist) * 2u);
        } else {
          pending_scores.resize(size_t(g_hist));
          std::memcpy(pending_scores.data(), pf_qsa_scores_vaddr, size_t(g_hist) * 4u);
        }
        pending_plan_idx = static_cast<int>(plans.size()) - 1;
        pending_g_hist = g_hist;
        if (profile) prof_pf_qsa_gath_us += (now_us() - tga0);
      }

      // Append strictly g_slice newly computed keys into device qsa_sel_k_vaddr for subsequent slices
      if (qsa_score_is_bf16) {
        if (!qsa_group_is_bf16) sync_qsa_compressed_bf16(s, size_t(g_hist), size_t(g_slice));
        std::memcpy(static_cast<uint16_t*>(qsa_sel_k_vaddr) + size_t(g_hist) * 128u,
                    qsa_compressed_bf16[s].data() + size_t(g_hist) * 128u,
                    size_t(g_slice) * 128u * 2u);
      } else {
        std::memcpy(static_cast<float*>(qsa_sel_k_vaddr) + size_t(g_hist) * 128u,
                    qsa_compressed[s].data() + size_t(g_hist) * 128u,
                    size_t(g_slice) * 128u * 4u);
      }
      cpu_dsb_sy();
      off += slice_valid;
    }
    if (archive_deferred && !finish_deferred_archive()) return false;
    sync_qsa_compressed_bf16(s, size_t(g_init), size_t(g_add));
    {
      const double tga0 = profile ? now_us() : 0.0;
      finish_pending_topk();
      if (profile) prof_pf_qsa_gath_us += (now_us() - tga0);
    }

    // 5B) Phase B: Double-buffered 8-core FastPool Gather overlapped with asynchronous qwen4_pf_fa!
    // All 10 stages' KV are archived in Host RAM, so hk_buf[s] and hk_buf[(s+1)%10] form a zero-extra-ION
    // ping-pong pair. While TPU executes pf_fa(k) on bank_stage[k&1], 8 cores gather slice k+1 into bank_stage[(k+1)&1].
    if (!plans.empty()) {
      const int bank_stage[2] = {s, (s + 1) % kNumStages};
      const bool do_overlap = use_qsa_pf_overlap && (plans.size() > 1);
      if (do_overlap) {
        if (!plan0_pre_gathered) {
          const double tg0 = profile ? now_us() : 0.0;
          if (!gather_slice_into_bank(bank_stage[0], plans[0].off, plans[0].mq,
                                      plans[0].slice_valid, plans[0].sel_groups.data())) {
            return false;
          }
          if (profile) prof_pf_qsa_gath_us += (now_us() - tg0);
        }

        for (size_t pi = 0; pi < plans.size(); ++pi) {
          const auto& pl = plans[pi];
          const int cur_bs = bank_stage[pi & 1u];
          const auto& fa_s = fa_net->stages[pl.fa_st];
          update_fa_mask_if_needed(pl.mq, pl.slice_valid, pl.mk);

          const double tfa0 = profile ? now_us() : 0.0;
          bm_tensor_t fa_ins[4] = {
              make_t(view_mem(pf_q_buf, size_t(pl.off) * 4096 * 2, size_t(pl.mq) * 4096 * 2),
                     fa_net->input_dtypes[0], fa_s.input_shapes[0]),
              make_t(view_mem(hk_buf[cur_bs], 0, size_t(pl.mk) * kKvRowBytes),
                     fa_net->input_dtypes[1], fa_s.input_shapes[1]),
              make_t(view_mem(hv_buf[cur_bs], 0, size_t(pl.mk) * kKvRowBytes),
                     fa_net->input_dtypes[2], fa_s.input_shapes[2]),
              make_t(view_mem(pf_fa_mask_buf, 0, size_t(pl.mq) * pl.mk * (mask_is_f32 ? 4u : 2u)),
                     fa_net->input_dtypes[3], fa_s.input_shapes[3]),
          };
          bm_tensor_t fa_out = make_t(view_mem(pf_fa_out_buf, size_t(pl.off) * 4096 * 2, size_t(pl.mq) * 4096 * 2),
                                      fa_net->output_dtypes[0], fa_s.output_shapes[0]);
          if (!launch(fa_net, fa_ins, &fa_out)) return false;

          // Overlap 8-core gather of slice pi+1 into the alternate bank while TPU executes pf_fa(pi)
          if (pi + 1 < plans.size()) {
            const auto& nxt = plans[pi + 1];
            const int nxt_bs = bank_stage[(pi + 1) & 1u];
            if (!gather_slice_into_bank(nxt_bs, nxt.off, nxt.mq, nxt.slice_valid, nxt.sel_groups.data())) {
              plan_.sync(dev);
              return false;
            }
          }
          if (plan_.sync(dev) != BM_SUCCESS) return false;
          if (profile) prof_pf_fa_us += (now_us() - tfa0);
        }
      } else {
        for (size_t pi = 0; pi < plans.size(); ++pi) {
          const auto& pl = plans[pi];
          const auto& fa_s = fa_net->stages[pl.fa_st];
          update_fa_mask_if_needed(pl.mq, pl.slice_valid, pl.mk);
          const double tga0 = profile ? now_us() : 0.0;
          if (!gather_slice_into_bank(s, pl.off, pl.mq, pl.slice_valid, pl.sel_groups.data())) {
            return false;
          }
          if (profile) prof_pf_qsa_gath_us += (now_us() - tga0);
          const double tfa0 = profile ? now_us() : 0.0;
          bm_tensor_t fa_ins[4] = {
              make_t(view_mem(pf_q_buf, size_t(pl.off) * 4096 * 2, size_t(pl.mq) * 4096 * 2),
                     fa_net->input_dtypes[0], fa_s.input_shapes[0]),
              make_t(view_mem(hk_buf[s], 0, size_t(pl.mk) * kKvRowBytes),
                     fa_net->input_dtypes[1], fa_s.input_shapes[1]),
              make_t(view_mem(hv_buf[s], 0, size_t(pl.mk) * kKvRowBytes),
                     fa_net->input_dtypes[2], fa_s.input_shapes[2]),
              make_t(view_mem(pf_fa_mask_buf, 0, size_t(pl.mq) * pl.mk * (mask_is_f32 ? 4u : 2u)),
                     fa_net->input_dtypes[3], fa_s.input_shapes[3]),
          };
          bm_tensor_t fa_out = make_t(view_mem(pf_fa_out_buf, size_t(pl.off) * 4096 * 2, size_t(pl.mq) * 4096 * 2),
                                      fa_net->output_dtypes[0], fa_s.output_shapes[0]);
          if (!launch(fa_net, fa_ins, &fa_out) || plan_.sync(dev) != BM_SUCCESS) return false;
          if (profile) prof_pf_fa_us += (now_us() - tfa0);
        }
      }
    }

    // 6) Post-FA at full batch pad_L -> res_out (with MoE strictly over [0..vL))
    if (use_decoupled_pf) {
      const double tm0 = profile_ops ? now_us() : 0.0;
      const int alid = s * 4 + 3;
      const auto* mnet = pf_mid_net[alid];
      const auto& mst = mnet->stages[pf_st];
      const bool idx_is_32 = (mnet->output_dtypes[3] == BM_INT32 || mnet->output_dtypes[3] == BM_FLOAT32);
      bm_tensor_t mins[4] = {
          make_t(res_in, mnet->input_dtypes[0], mst.input_shapes[0]),
          make_t(view_mem(pf_fa_out_buf, 0, size_t(L) * 4096 * 2), mnet->input_dtypes[1], mst.input_shapes[1]),
          make_t(view_mem(pf_gate_buf, 0, size_t(L) * 4096 * 2), mnet->input_dtypes[2], mst.input_shapes[2]),
          make_t(view_mem(pf_ainj_buf, 0, size_t(L) * 4 * 2), mnet->input_dtypes[3], mst.input_shapes[3]),
      };
      bm_device_mem_t res_shared_view = view_mem(pf_res_shared_buf, 0, size_t(L) * kResDim * 2);
      bm_tensor_t mouts[5] = {
          make_t(res_shared_view, mnet->output_dtypes[0], mst.output_shapes[0]),
          make_t(view_mem(pf_mm_buf, 0, size_t(L) * kHidden * 2), mnet->output_dtypes[1], mst.output_shapes[1]),
          make_t(view_mem(pf_minj_buf, 0, size_t(L) * 4 * 2), mnet->output_dtypes[2], mst.output_shapes[2]),
          make_t(view_mem(pf_tk_idx_buf, 0, size_t(L) * 8 * (idx_is_32 ? 4u : 2u)), mnet->output_dtypes[3], mst.output_shapes[3]),
          make_t(view_mem(pf_tk_w_buf, 0, size_t(L) * 8 * ((mnet->output_dtypes[4] == BM_FLOAT32) ? 4u : 2u)), mnet->output_dtypes[4], mst.output_shapes[4]),
      };
      if (!launch(mnet, mins, mouts)) return false;
      if (profile_ops) {
        if (plan_.sync(dev) != BM_SUCCESS) return false;
        prof_pf_mid_us += (now_us() - tm0);
      }
      return launch_pf_moe_and_add(alid, pf_st, L, vL, res_shared_view, res_out);
    }
    {
      const auto* net = pf_attn_post_net[s];
      const auto& st = net->stages[pf_st];
      bm_tensor_t ins[4] = {
          make_t(res_in, net->input_dtypes[0], st.input_shapes[0]),
          make_t(view_mem(pf_fa_out_buf, 0, size_t(L) * 4096 * 2), net->input_dtypes[1], st.input_shapes[1]),
          make_t(view_mem(pf_gate_buf, 0, size_t(L) * 4096 * 2), net->input_dtypes[2], st.input_shapes[2]),
          make_t(view_mem(pf_ainj_buf, 0, size_t(L) * 4 * 2), net->input_dtypes[3], st.input_shapes[3]),
      };
      bm_tensor_t out0 = make_t(res_out, net->output_dtypes[0], st.output_shapes[0]);
      return launch(net, ins, &out0);
    }
  }

  // Gate 2: Batched QSA sparse Prefill for pos >= 2048 (requires length % 4 == 0).
  bool prefill_chunk_batched_qsa(const int32_t* token_ids, int count,
                                 const int32_t* patches, const float* image_embeds, int num_image_embeds,
                                 int* img_cursor, bool compute_logits, int* out_next, float* out_logits,
                                 int* out_done, CrossPrefetchState* cross_in = nullptr) {
    *out_done = 0;
    if (!use_batched_prefill || !has_batched_qsa || pf_lens.empty() || count < pf_lens.front()) return true;
    if ((length % kQsaGroup) != 0) return true;

    int tail_reserve = 0;
    const char* tr_env = std::getenv("CV_Q4F_QSA_EXACT_TAIL");
    if (tr_env && tr_env[0]) tail_reserve = std::max(0, std::atoi(tr_env));
    const int max_batched_n = std::max(0, count - (compute_logits ? tail_reserve : 0));

    const bool direct_mode = (ple_mem_mode == PleMemMode::EmmcDirect);
    int chunk_limit = pf_max_len;
    if (direct_mode && prefill_async_enabled) {
      const char* ec_env = std::getenv("CV_Q4F_PF_EMMC_CHUNK");
      if (ec_env && ec_env[0]) {
        const int v = std::atoi(ec_env);
        if (v >= pf_lens.front()) chunk_limit = std::min(chunk_limit, v);
      }
    }

    const std::vector<PfChunk> chunk_plan = plan_pf_chunks(max_batched_n, length, chunk_limit, /*is_qsa=*/true);
    if (chunk_plan.empty()) return true;

    int total_batched = 0;
    for (const auto& c : chunk_plan) total_batched += c.valid_L;

    // O6: Prefer ION-resident 128K QSA KV archive + BF16 D2D QSA Prefill on 64 GB boards;
    // gracefully fall back to Host-RAM KV if CV_Q4F_ION_KV=0 or ION allocation fails.
    bool use_ion_qsa_pf = false;
    if (ion_kv_default_enabled && qsa_kv_gather_net && qsa_group_is_bf16 && qsa_score_is_bf16) {
      if (ensure_ion_kv_archived(total_batched) &&
          ion_qsa_keys_cap >= ion_qsa_keys_cap_for_arch(ion_kv_groups_cap) &&
          pick_qsa_kv_gather_stage(ion_kv_groups_cap, kQsaTopGroups + 64) >= 0) {
        use_ion_qsa_pf = true;
      }
    }
    if (use_ion_qsa_pf) {
      if (qsa_groups_done < length / kQsaGroup) {
        if (!prepare_ion_qsa_history()) return false;
      }
      if (!ensure_ion_qsa_keys_synced()) return false;
    } else {
      if (ion_kv_active) {
        if (!sync_ion_kv_to_host()) return false;
        free_active_ion_kv();
      }
      if (!ensure_host_kv_archived() || !ensure_host_hist_synced() || !ensure_qsa_compressed_upto(length)) {
        return false;
      }
    }
    FgBusyGuard fg_guard(this);
    wait_spec_idle();
    invalidate_qsa_slot_cache();

    const bool has_cross_in = (direct_mode && cross_in && cross_in->active &&
                               cross_in->target_vL == chunk_plan[0].valid_L);
    const int base_ple_bank = has_cross_in ? cross_in->bank_idx : 0;
    const bool async_double_buf = (direct_mode && prefill_async_enabled && chunk_plan.size() > 1);
    std::vector<int32_t> all_ple_wins;
    if (direct_mode) {
      all_ple_wins.resize(size_t(total_batched) * 3);
      int32_t sim_prev0 = ple_prev[0];
      int32_t sim_prev1 = ple_prev[1];
      for (int i = 0; i < total_batched; ++i) {
        const int32_t t = token_ids[i];
        if (t < 0 || t >= kVocab) return false;
        all_ple_wins[size_t(i) * 3 + 0] = t;
        all_ple_wins[size_t(i) * 3 + 1] = sim_prev1;
        all_ple_wins[size_t(i) * 3 + 2] = sim_prev0;
        if (t == eos_id) {
          sim_prev0 = eos_id;
          sim_prev1 = eos_id;
        } else {
          sim_prev0 = sim_prev1;
          sim_prev1 = t;
        }
      }
    }

    std::thread bg_pf_th;
    bool bg_pf_active = false;
    bool bg_pf_ok = true;
    BatchPleDelta bg_pf_delta{};
    int bg_pf_n = 0;
    struct BgJoinGuard {
      std::thread* th;
      ~BgJoinGuard() {
        if (th && th->joinable()) th->join();
      }
    } bg_guard{&bg_pf_th};

    int done = 0;
    for (size_t ci = 0; ci < chunk_plan.size(); ++ci) {
      const int vL = chunk_plan[ci].valid_L;
      const int L = chunk_plan[ci].pad_L;
      const int pf_st = pick_pf_len_stage(L);
      if (pf_st < 0) return false;
      const bool is_last_chunk = (ci + 1 == chunk_plan.size());
      const bool emit_logits_here = (is_last_chunk && (count - total_batched) == 0 && compute_logits);
      const int ple_bank_idx = (async_double_buf || has_cross_in) ? ((base_ple_bank + int(ci & 1u)) & 1) : 0;

      if (profile) reset_pf_prof();
      const double t0 = profile ? now_us() : 0.0;

      std::vector<int32_t> ple_wins(size_t(vL) * 3);
      std::vector<int> img_row_idx(size_t(vL), -1);
      std::vector<float> chunk_cos_f32(size_t(vL) * kRopeDim);
      std::vector<float> chunk_sin_f32(size_t(vL) * kRopeDim);
      uint16_t* cos_p = static_cast<uint16_t*>(pf_cos_packed_vaddr);
      uint16_t* sin_p = static_cast<uint16_t*>(pf_sin_packed_vaddr);
      for (int i = 0; i < vL; ++i) {
        const int32_t t = token_ids[done + i];
        if (t < 0 || t >= kVocab) return false;
        const int32_t prev_t = ple_prev[1];
        const int32_t older_t = ple_prev[0];
        ple_wins[size_t(i) * 3 + 0] = t;
        ple_wins[size_t(i) * 3 + 1] = prev_t;
        ple_wins[size_t(i) * 3 + 2] = older_t;
        if (t == eos_id) {
          ple_prev[0] = eos_id;
          ple_prev[1] = eos_id;
        } else {
          ple_prev[0] = ple_prev[1];
          ple_prev[1] = t;
          session_trans.record(older_t == eos_id ? -1 : older_t, prev_t == eos_id ? -1 : prev_t, t);
        }
        const int patch = patches ? patches[done + i] : -1;
        if (patch >= 0) {
          if (!image_embeds || *img_cursor >= num_image_embeds) return false;
          img_row_idx[i] = (*img_cursor)++;
        }
        if (position < 0 || position >= capacity) return false;
        float* c_f32 = chunk_cos_f32.data() + size_t(i) * kRopeDim;
        float* s_f32 = chunk_sin_f32.data() + size_t(i) * kRopeDim;
        uint16_t c_bf[kRopeDim], s_bf[kRopeDim];
        position = mrope.step(position, patch, c_f32, s_f32, c_bf, s_bf);
        std::memcpy(cos_p + size_t(i) * kRopeDim, c_bf, kRopeDim * 2);
        std::memcpy(sin_p + size_t(i) * kRopeDim, s_bf, kRopeDim * 2);
      }

      uint16_t* pf_res_p = static_cast<uint16_t*>(pf_res_vaddr);
      uint16_t* pf_ple_p = static_cast<uint16_t*>(pf_ple_vaddr[ple_bank_idx]);
      BatchPleDelta l0_ple_delta{};
      bool l0_ple_ok = true;
      bool l0_ple_active = false;
      std::thread l0_ple_th;
      BgJoinGuard l0_guard{&l0_ple_th};

      if (direct_mode) {
        const bool consume_cross_now = (ci == 0 && has_cross_in && cross_in->active);
        const bool do_l0_overlap = (!bg_pf_active && !consume_cross_now &&
                                    prefill_async_enabled && l0_ple_overlap_enabled);
        if (consume_cross_now) {
          if (cross_in->th.joinable()) cross_in->th.join();
          cross_in->active = false;
          if (!cross_in->ok) return false;
          merge_batch_ple_delta(cross_in->delta, cross_in->target_vL);
        } else if (bg_pf_active) {
          if (bg_pf_th.joinable()) bg_pf_th.join();
          bg_pf_active = false;
          if (!bg_pf_ok) return false;
          merge_batch_ple_delta(bg_pf_delta, bg_pf_n);
        } else if (!do_l0_overlap) {
          BatchPleDelta d{};
          if (!fill_ple_batch_direct(ple_wins.data(), vL, pf_ple_p, fg_ple_io, &d)) return false;
          merge_batch_ple_delta(d, vL);
        }
        uint16_t tmp_emb[kHidden];
        for (int i = 0; i < vL; ++i) {
          if (img_row_idx[i] >= 0) {
            const float* row_f = image_embeds + size_t(img_row_idx[i]) * kHidden;
            for (int k = 0; k < kHidden; ++k) tmp_emb[k] = f32_to_bf16(row_f[k]);
          } else {
            const int32_t t = token_ids[done + i];
            embed.lookup_bf16(t, tmp_emb);
          }
          tile4_row_bf16(pf_res_p + size_t(i) * kResDim, tmp_emb);
        }
        if (do_l0_overlap) {
          l0_ple_active = true;
          l0_ple_ok = true;
          l0_ple_delta = BatchPleDelta{};
          const int32_t* pw_ptr = ple_wins.data();
          l0_ple_th = std::thread([this, pw_ptr, vL, pf_ple_p, &l0_ple_ok, &l0_ple_delta]() {
            l0_ple_ok = fill_ple_batch_direct(pw_ptr, vL, pf_ple_p, fg_ple_io, &l0_ple_delta);
          });
        }
      } else {
        const double t_pf_ple0 = now_us();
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
              embed.lookup_bf16(t, tmp_emb);
            }
            tile4_row_bf16(pf_res_p + size_t(i) * kResDim, tmp_emb);
          }
        };
        const int n_threads = std::min(4, std::max(1, vL / 16));
        if (n_threads <= 1) {
          worker(0, vL);
        } else {
          std::vector<std::thread> pool;
          pool.reserve(size_t(n_threads - 1));
          const int step = (vL + n_threads - 1) / n_threads;
          for (int ti = 1; ti < n_threads; ++ti) {
            int lo = ti * step;
            int hi = std::min(vL, lo + step);
            if (lo < hi) pool.emplace_back(worker, lo, hi);
          }
          worker(0, std::min(vL, step));
          for (auto& th : pool) th.join();
        }
        ple_stats.last_prefill_ple_us = now_us() - t_pf_ple0;
        ple_stats.prefill_tokens += static_cast<uint64_t>(vL);
        const uint64_t tot_lk = static_cast<uint64_t>(vL) * ple_hdr.num_heads;
        ple_stats.lookups += tot_lk;
        ple_stats.hits += tot_lk;
        ple_stats.bigram_lookups += tot_lk / 2u;
        ple_stats.bigram_hits += tot_lk / 2u;
        ple_stats.trigram_lookups += tot_lk / 2u;
        ple_stats.trigram_hits += tot_lk / 2u;
      }
      if (vL < L) {
        const size_t pad_rows = size_t(L - vL);
        std::memset(pf_res_p + size_t(vL) * kResDim, 0, pad_rows * kResDim * 2);
        if (!l0_ple_active) {
          std::memset(pf_ple_p + size_t(vL) * kHidden, 0, pad_rows * kHidden * 2);
        }
        std::memset(cos_p + size_t(vL) * kRopeDim, 0, pad_rows * kRopeDim * 2);
        std::memset(sin_p + size_t(vL) * kRopeDim, 0, pad_rows * kRopeDim * 2);
      }
      cpu_dsb_sy();

      const double t1 = profile ? now_us() : 0.0;

      auto kick_next_qsa_ple = [&]() {
        if (async_double_buf && !is_last_chunk) {
          const int next_done = done + vL;
          const int next_vL = chunk_plan[ci + 1].valid_L;
          const int next_bank = 1 - ple_bank_idx;
          const int32_t* next_wins = all_ple_wins.data() + size_t(next_done) * 3;
          uint16_t* next_dst = static_cast<uint16_t*>(pf_ple_vaddr[next_bank]);
          bg_pf_ok = true;
          bg_pf_delta = BatchPleDelta{};
          bg_pf_n = next_vL;
          bg_pf_active = true;
          bg_pf_th = std::thread([this, next_wins, next_vL, next_dst, &bg_pf_ok, &bg_pf_delta]() {
            bg_pf_ok = fill_ple_batch_direct(next_wins, next_vL, next_dst, bg_ple_io, &bg_pf_delta);
          });
        }
      };

      if (!l0_ple_active) {
        kick_next_qsa_ple();
      }

      const int cb_in = conv_bank;
      const int cb_out = 1 - conv_bank;
      const int pb_in = ple_bank;
      const int pb_out = 1 - ple_bank;
      bm_device_mem_t res_cur = view_mem(pf_res_buf, 0, size_t(L) * kResDim * 2);
      bm_device_mem_t res_alt = view_mem(pf_res_buf2, 0, size_t(L) * kResDim * 2);
      bm_device_mem_t ple_m = view_mem(pf_ple_buf[ple_bank_idx], 0, size_t(L) * kHidden * 2);

      for (int s = 0; s < kNumStages; ++s) {
        for (int j = 0; j < kLinearPerStage; ++j) {
          const int lid = s * 4 + j;
          if (lid == 1 && l0_ple_active) {
            if (l0_ple_th.joinable()) l0_ple_th.join();
            l0_ple_active = false;
            if (!l0_ple_ok) return false;
            merge_batch_ple_delta(l0_ple_delta, vL);
            if (vL < L) {
              std::memset(pf_ple_p + size_t(vL) * kHidden, 0, size_t(L - vL) * kHidden * 2);
            }
            cpu_dsb_sy();
            kick_next_qsa_ple();
          }
          if (!launch_pf_lin_layer(lid, pf_st, vL, res_cur, res_alt, ple_m, cb_in, cb_out, pb_in, pb_out)) {
            return false;
          }
          std::swap(res_cur, res_alt);
        }
        if (!launch_pf_attn_qsa(s, pf_st, length, L, vL, chunk_cos_f32.data(), chunk_sin_f32.data(),
                                res_cur, res_alt)) {
          return false;
        }
        std::swap(res_cur, res_alt);
        if (!sync_dev()) return false;
      }

      if (emit_logits_here) {
        const double tlm0 = profile ? now_us() : 0.0;
        bm_device_mem_t last_res = view_mem(res_cur, size_t(vL - 1) * kResDim * 2, kResDim * 2);
        if (!launch_lm_head(last_res) || !sync_dev()) return false;
        if (profile) prof_pf_lm_us += (now_us() - tlm0);
      }

      conv_bank = cb_out;
      ple_bank = pb_out;
      length += vL;
      if (use_ion_qsa_pf) {
        ion_kv_archived_len = length;
        qsa_groups_done = length / kQsaGroup;
        ion_qsa_keys_synced = qsa_groups_done;
        qsa_tail_valid_start = -1;
        qsa_tail_valid_rows = 0;
        if (is_last_chunk) {
          // Pre-zero the next 256-row sliding lookahead window (~5 MiB, ~0.25 ms) at the end of prefill
          // so Decode Step 0..255 runs zero ION memsets and preserves the exact 11-sync decode path.
          if (!ensure_ion_kv_zeroed_upto(length + kIonKvZeroAheadRows, length)) return false;
        }
      } else {
        host_kv_len = length;
        qsa_groups_done = length / kQsaGroup;
      }
      host_hist_synced = length;
      hist_base = length;
      done += vL;

      if (profile) {
        const double t2 = now_us();
        std::fprintf(stderr,
                     "[q4f-prof] batched_qsa valid_L=%d pad_L=%d pos=%d ion_kv=%d front_ms=%.2f tpu_ms=%.2f tot_ms=%.2f | "
                     "ops(pre=%.2f gdn=%.2f tail=%.2f attn_pre=%.2f qsa_grp=%.2f qsa_sc=%.2f qsa_gath=%.2f fa=%.2f mid=%.2f hc=%.2f lm=%.2f ms) | "
                     "moe(calls=%d waves=%d 12x=%d 8x=%d 4x=%d 2x=%d 1x=%d sync_mid=%.2f inv_mid=%.2f plan=%.2f g0=%.2f "
                     "pipe_sync=%.2f pipe_cpu=%.2f scat_last=%.2f cvt=%.2f ms)\n",
                     vL, L, length - vL, int(use_ion_qsa_pf),
                     (t1 - t0) / 1e3, (t2 - t1) / 1e3, (t2 - t0) / 1e3,
                     prof_pf_pre_us / 1e3, prof_pf_gdn_us / 1e3, prof_pf_tail_us / 1e3,
                     prof_pf_attn_pre_us / 1e3, prof_pf_qsa_grp_us / 1e3, prof_pf_qsa_sc_us / 1e3,
                     prof_pf_qsa_gath_us / 1e3, prof_pf_fa_us / 1e3, prof_pf_mid_us / 1e3,
                     prof_pf_hc_us / 1e3, prof_pf_lm_us / 1e3,
                     prof_moe_calls, prof_moe_waves, prof_moe_12x_jobs, prof_moe_8x_jobs,
                     prof_moe_4x_jobs, prof_moe_2x_jobs, prof_moe_1x_jobs,
                     prof_moe_sync_mid_us / 1e3, prof_moe_inv_mid_us / 1e3, prof_moe_plan_us / 1e3,
                     prof_moe_gather0_us / 1e3, prof_moe_pipe_sync_us / 1e3, prof_moe_pipe_cpu_us / 1e3,
                     prof_moe_scatter_last_us / 1e3, prof_moe_cvt_us / 1e3);
        reset_pf_prof();
      }
    }

    *out_done = done;
    if (done == count && compute_logits) {
      return read_logits_and_argmax(out_next, out_logits);
    }
    return true;
  }

  // Pipelined multi-token prefill for tokens all at pos < 2051 (text or VLM!).
  bool prefill_chunk_causal(const int32_t* token_ids, int count,
                            const int32_t* patches, const float* image_embeds, int num_image_embeds, int* img_cursor,
                            bool compute_logits, int* out_next, float* out_logits) {
    FgBusyGuard fg_guard(this);
    wait_spec_idle();
    if (qsa_slot_any_valid) invalidate_qsa_slot_cache();
    const bool cpu_front = (use_cpu_ple && use_cpu_embed && use_cpu_rope);
    const bool fast_front = (!cpu_front && use_ple_quad && embed_is_bf16_tiled && ple_ids_two_stage);
    const bool direct_mode = (cpu_front && ple_mem_mode == PleMemMode::EmmcDirect);
    const bool async_double_buf = (direct_mode && prefill_async_enabled && count > 64);
    const int chunk_cap = async_double_buf ? std::min(64, pf_cap) : pf_cap;

    // Precompute full PLE windows for direct_mode so Chunk k+1 can be prefetched in parallel with Chunk k TPU run
    std::vector<int32_t> all_ple_wins;
    if (direct_mode) {
      all_ple_wins.resize(size_t(count) * 3);
      int32_t sim_prev0 = ple_prev[0];
      int32_t sim_prev1 = ple_prev[1];
      for (int i = 0; i < count; ++i) {
        const int32_t t = token_ids[i];
        if (t < 0 || t >= kVocab) return false;
        all_ple_wins[size_t(i) * 3 + 0] = t;
        all_ple_wins[size_t(i) * 3 + 1] = sim_prev1;
        all_ple_wins[size_t(i) * 3 + 2] = sim_prev0;
        if (t == eos_id) {
          sim_prev0 = eos_id;
          sim_prev1 = eos_id;
        } else {
          sim_prev0 = sim_prev1;
          sim_prev1 = t;
        }
      }
    }

    std::thread bg_pf_th;
    bool bg_pf_active = false;
    bool bg_pf_ok = true;
    BatchPleDelta bg_pf_delta{};
    int bg_pf_n = 0;
    struct BgJoinGuard {
      std::thread* th;
      ~BgJoinGuard() {
        if (th && th->joinable()) th->join();
      }
    } bg_guard{&bg_pf_th};

    int done = 0;
    int chunk_idx = 0;
    while (done < count) {
      int n = std::min(count - done, chunk_cap);
      bool is_last_chunk = (done + n == count);
      const int ple_bank_idx = async_double_buf ? (chunk_idx & 1) : 0;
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
        if (use_shift_stage) {
          for (int k = 0; k <= cur_pos; ++k) h_mrow[k] = bf_zero;
          for (int k = cur_pos + 1; k < win; ++k) h_mrow[k] = bf_neg;
          std::memcpy(pf_mask_p + size_t(i) * kMaskStrideElems, h_mrow, size_t(win) * 2);
        } else {
          for (int k = 0; k < cur_pos; ++k) h_mrow[k] = bf_zero;
          for (int k = cur_pos; k < win; ++k) h_mrow[k] = bf_neg;
          h_mrow[win] = bf_zero;
          std::memcpy(pf_mask_p + size_t(i) * kMaskStrideElems, h_mrow, size_t(win + 1) * 2);
        }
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
          const int32_t prev_t = ple_prev[1];
          const int32_t older_t = ple_prev[0];
          ple_wins[size_t(i) * 3 + 0] = t;
          ple_wins[size_t(i) * 3 + 1] = prev_t;
          ple_wins[size_t(i) * 3 + 2] = older_t;
          if (t == eos_id) {
            ple_prev[0] = eos_id;
            ple_prev[1] = eos_id;
          } else {
            ple_prev[0] = ple_prev[1];
            ple_prev[1] = t;
            session_trans.record(older_t == eos_id ? -1 : older_t, prev_t == eos_id ? -1 : prev_t, t);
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

        // 2) CPU PLE + Embed lookup into WC mmap pf_ple_buf[ple_bank_idx] & pf_res_buf
        uint16_t* pf_res_p = static_cast<uint16_t*>(pf_res_vaddr);
        uint16_t* pf_ple_p = static_cast<uint16_t*>(pf_ple_vaddr[ple_bank_idx]);
        if (direct_mode) {
          if (bg_pf_active) {
            if (bg_pf_th.joinable()) bg_pf_th.join();
            bg_pf_active = false;
            if (!bg_pf_ok) return false;
            merge_batch_ple_delta(bg_pf_delta, bg_pf_n);
          } else {
            BatchPleDelta d{};
            if (!fill_ple_batch_direct(ple_wins.data(), n, pf_ple_p, fg_ple_io, &d)) return false;
            merge_batch_ple_delta(d, n);
          }
          uint16_t tmp_emb[kHidden];
          for (int i = 0; i < n; ++i) {
            if (img_row_idx[i] >= 0) {
              const float* row_f = image_embeds + size_t(img_row_idx[i]) * kHidden;
              for (int k = 0; k < kHidden; ++k) tmp_emb[k] = f32_to_bf16(row_f[k]);
            } else {
              const int32_t t = token_ids[done + i];
              embed.lookup_bf16(t, tmp_emb);
            }
            tile4_row_bf16(pf_res_p + size_t(i) * kResDim, tmp_emb);
          }
        } else {
          const double t_pf_ple0 = now_us();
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
                embed.lookup_bf16(t, tmp_emb);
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
          ple_stats.last_prefill_ple_us = now_us() - t_pf_ple0;
          ple_stats.prefill_tokens += static_cast<uint64_t>(n);
          const uint64_t tot_lk = static_cast<uint64_t>(n) * ple_hdr.num_heads;
          ple_stats.lookups += tot_lk;
          ple_stats.hits += tot_lk;
          ple_stats.bigram_lookups += tot_lk / 2u;
          ple_stats.bigram_hits += tot_lk / 2u;
          ple_stats.trigram_lookups += tot_lk / 2u;
          ple_stats.trigram_hits += tot_lk / 2u;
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
          bm_device_mem_t ple_dst = view_mem(pf_ple_buf[0], size_t(off) * kHidden * 2, 8 * kHidden * 2);
          if (!launch_ple_quad_stage(1, ple_dst)) return false;
          if (plan_.sync(dev) != BM_SUCCESS) return false;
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
        uint16_t* pf_ple_p = static_cast<uint16_t*>(pf_ple_vaddr[0]);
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
            if (!launch(embed_net, &in0, &out0) || plan_.sync(dev) != BM_SUCCESS) return false;
          }
          {
            const auto& st = ple_ids_net->stages[0];
            bm_tensor_t in0 = make_t(ple_win_dev, ple_ids_net->input_dtypes[0], st.input_shapes[0]);
            bm_tensor_t out0 = make_t(ple_ids_out_dev, ple_ids_net->output_dtypes[0], st.output_shapes[0]);
            if (!launch(ple_ids_net, &in0, &out0) || plan_.sync(dev) != BM_SUCCESS) return false;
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
            if ((i % 12 == 11 || i + 1 == n) && plan_.sync(dev) != BM_SUCCESS) return false;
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
            if (plan_.sync(dev) != BM_SUCCESS) return false;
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

      // Kick off Chunk k+1 LBA-sorted PLE prefetch into alternate WC bank while Chunk k runs on TPU (~1.4s/64 tok)!
      if (async_double_buf && !is_last_chunk) {
        const int next_done = done + n;
        const int next_n = std::min(count - next_done, chunk_cap);
        const int next_bank = 1 - ple_bank_idx;
        const int32_t* next_wins = all_ple_wins.data() + size_t(next_done) * 3;
        uint16_t* next_dst = static_cast<uint16_t*>(pf_ple_vaddr[next_bank]);
        bg_pf_ok = true;
        bg_pf_delta = BatchPleDelta{};
        bg_pf_n = next_n;
        bg_pf_active = true;
        bg_pf_th = std::thread([this, next_wins, next_n, next_dst, &bg_pf_ok, &bg_pf_delta]() {
          bg_pf_ok = fill_ple_batch_direct(next_wins, next_n, next_dst, bg_ple_io, &bg_pf_delta);
        });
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
        bm_device_mem_t ple_m = view_mem(pf_ple_buf[ple_bank_idx], size_t(i) * kHidden * 2, kHidden * 2);
        bm_device_mem_t cos_m = view_mem(pf_cos_buf, size_t(i) * kRopeStrideElems * 2, kRopeDim * 2);
        bm_device_mem_t sin_m = view_mem(pf_sin_buf, size_t(i) * kRopeStrideElems * 2, kRopeDim * 2);
        bm_device_mem_t msk_m = view_mem(pf_mask_buf, size_t(i) * kMaskStrideElems * 2,
                                         size_t(use_shift_stage ? win : (win + 1)) * 2);

        if (use_shift_stage) {
          const size_t kv_off = size_t(cur_pos) * kKvRowBytes;
          auto mx_view = [&](int s) -> bm_device_mem_t {
            return dev_only_hist ? view_mem(dev_mixed_hist[s], size_t(cur_pos) * kHidden * 2, kHidden * 2)
                                 : view_mem(pf_mixed_buf[s], size_t(i) * kHidden * 2, kHidden * 2);
          };
          if (!launch_shift_head(r_in0, res_buf[1], shift_qg_buf[0], shift_ainj_buf[0],
                                 view_mem(hk_buf[0], kv_off, kKvRowBytes),
                                 view_mem(hv_buf[0], kv_off, kKvRowBytes),
                                 mx_view(0), cos_m, sin_m, ple_m,
                                 cb_in, cb_out, pb_in, pb_out)) {
            return false;
          }
          for (int s = 0; s < kNumStages - 1; ++s) {
            if (!launch_shift_stage(s, st_idx,
                                    res_buf[(s + 1) & 1], res_buf[s & 1],
                                    shift_qg_buf[s & 1], shift_ainj_buf[s & 1],
                                    shift_qg_buf[(s + 1) & 1], shift_ainj_buf[(s + 1) & 1],
                                    view_mem(hk_buf[s + 1], kv_off, kKvRowBytes),
                                    view_mem(hv_buf[s + 1], kv_off, kKvRowBytes),
                                    mx_view(s + 1), cos_m, sin_m, msk_m,
                                    cb_in, cb_out)) {
              return false;
            }
          }
          if (!launch_shift_tail(st_idx, res_buf[0], res_buf[1],
                                 shift_qg_buf[1], shift_ainj_buf[1], msk_m)) {
            return false;
          }
          conv_bank = cb_out;
          ple_bank = pb_out;
          if (is_last_chunk && compute_logits && i + 1 == n) {
            if (!launch_lm_head(res_buf[1])) return false;
          }
        } else {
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
        }
        if (plan_.sync(dev) != BM_SUCCESS) return false;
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
      ++chunk_idx;
    }

    if (compute_logits) {
      return read_logits_and_argmax(out_next, out_logits);
    }
    return true;
  }

  // O6: 1-Pass Half-Layer Shifted QSA Decode for pos >= 2051 up to capacity - 1 (131071).
  // - 64 GB ION-KV path: 11 syncs total (Head + 9x[Gather+ShiftStage+QsaGroup+QsaScore] + [Gather+Tail+LMHead]),
  //   0 2-pass recomputation, 0 rec_backup, 0 CPU KV gather, 0 CPU QSA scoring!
  // - 32 GB Host fallback (CV_Q4F_ION_KV=0): still 1-Pass 11-sync ShiftStage (0 2-pass recomputation!),
  //   using paged Host-RAM KV + incremental CPU gather into hk_buf/hv_buf.
  bool step_one_qsa_shift(int32_t tok, int patch, const float* img_embed_opt,
                          bool compute_logits, int* out_next, float* out_logits,
                          const uint16_t* precomputed_ple_opt = nullptr) {
    FgBusyGuard fg_guard(this);
    const int pos = length;
    if (pos < kQsaExactThreshold || pos >= capacity) return false;
    if (position < 0 || position >= capacity) return false;
    if (!use_cpu_ple || !use_cpu_embed || !use_cpu_rope) return false;
    if (tok < 0 || tok >= kVocab) return false;

    const int grp_idx = pos / kQsaGroup;
    const int grp_row = pos % kQsaGroup;
    const int grp_start = grp_idx * kQsaGroup;
    const int complete = (pos + 1) / kQsaGroup;
    const int sc_st_1 = (qsa_score_net && qsa_score_is_bf16) ? pick_qsa_score_stage(1, complete) : -1;

    // 1) Decide ION-KV 1-Pass fast path vs Host-KV 1-Pass fallback
    bool use_ion_fast = false;
    if (ion_kv_default_enabled && qsa_kv_gather_net && qsa_group_is_bf16 && qsa_score_is_bf16 && sc_st_1 >= 0) {
      if (ensure_ion_kv_archived(/*extra_headroom_rows=*/1)) {
        const int g_pad = qsa_score_configs[size_t(sc_st_1)].second;
        if (ion_kv_active && ion_qsa_keys_cap >= g_pad &&
            pick_qsa_kv_gather_stage(ion_kv_groups_cap, kQsaTopGroups + 1) >= 0) {
          use_ion_fast = true;
        }
      }
    }

    if (use_ion_fast) {
      // Compress any pending causal groups [qsa_groups_done .. pos/4) and sync into ION keys + tail buffer
      if (qsa_groups_done < pos / kQsaGroup) {
        if (!prepare_ion_qsa_history()) return false;
      } else if (grp_row > 0 && (qsa_tail_valid_start != grp_start || qsa_tail_valid_rows < grp_row)) {
        if (!ensure_host_hist_synced()) return false;
      }
      if (!ensure_ion_qsa_keys_synced()) return false;
      if (!ensure_qsa_tail_mixed_ready(grp_start, grp_row)) return false;
    } else {
      if (ion_kv_active) {
        if (!sync_ion_kv_to_host()) return false;
        free_active_ion_kv();
      }
      if (!ensure_host_kv_archived()) return false;
      if (!ensure_host_hist_synced()) return false;
      if (!ensure_qsa_compressed_upto(pos)) return false;
    }

    const double t_step0 = profile ? now_us() : 0.0;

    // 2) CPU PLE + Embed + M-RoPE into WC mmap inputs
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
      session_trans.record(older_t == eos_id ? -1 : older_t, prev_t == eos_id ? -1 : prev_t, tok);
    }
    uint16_t h_ple[kHidden];
    if (precomputed_ple_opt) {
      std::memcpy(h_ple, precomputed_ple_opt, kHidden * 2);
    } else {
      const double t_ple0 = now_us();
      if (!lookup_ple_token(tok, prev_t, older_t, h_ple, /*check_spec_rescue=*/true)) return false;
      ple_stats.last_decode_ple_us = now_us() - t_ple0;
      ple_stats.decode_steps += 1;
    }
    uint16_t h_emb[kHidden];
    if (patch >= 0 && img_embed_opt) {
      for (int k = 0; k < kHidden; ++k) h_emb[k] = f32_to_bf16(img_embed_opt[k]);
    } else {
      embed.lookup_bf16(tok, h_emb);
    }

    const int local_grp_start = grp_start - hist_base;
    if (local_grp_start < 0 || size_t(local_grp_start + grp_row + 1) * kRopeDim > cos_hist.size()) {
      return false;
    }
    const bool use_q1 = (use_ion_fast && grp_row < kQsaGroup - 1 && qsa_group_q1_stage >= 0);
    if (use_ion_fast) {
      if (use_q1) {
        if (qsa_group_cs_is_bf16) {
          std::memcpy(qsa_tail_cos_vaddr, h_c, kRopeDim * 2u);
          std::memcpy(qsa_tail_sin_vaddr, h_s, kRopeDim * 2u);
        } else {
          std::memcpy(qsa_tail_cos_vaddr, h_cos, kRopeDim * 4u);
          std::memcpy(qsa_tail_sin_vaddr, h_sin, kRopeDim * 4u);
        }
      } else if (qsa_group_cs_is_bf16) {
        uint16_t* tc_p = static_cast<uint16_t*>(qsa_tail_cos_vaddr);
        uint16_t* ts_p = static_cast<uint16_t*>(qsa_tail_sin_vaddr);
        std::memset(tc_p, 0, 4u * kRopeDim * 2u);
        std::memset(ts_p, 0, 4u * kRopeDim * 2u);
        for (int r = 0; r <= grp_row; ++r) {
          const float* cf = cos_hist.data() + size_t(local_grp_start + r) * kRopeDim;
          const float* sf = sin_hist.data() + size_t(local_grp_start + r) * kRopeDim;
          for (int d = 0; d < kRopeDim; ++d) {
            tc_p[r * kRopeDim + d] = f32_to_bf16(cf[d]);
            ts_p[r * kRopeDim + d] = f32_to_bf16(sf[d]);
          }
        }
      } else {
        float* tc_p = static_cast<float*>(qsa_tail_cos_vaddr);
        float* ts_p = static_cast<float*>(qsa_tail_sin_vaddr);
        std::memset(tc_p, 0, 4u * kRopeDim * 4u);
        std::memset(ts_p, 0, 4u * kRopeDim * 4u);
        for (int r = 0; r <= grp_row; ++r) {
          std::memcpy(tc_p + r * kRopeDim, cos_hist.data() + size_t(local_grp_start + r) * kRopeDim, kRopeDim * 4u);
          std::memcpy(ts_p + r * kRopeDim, sin_hist.data() + size_t(local_grp_start + r) * kRopeDim, kRopeDim * 4u);
        }
      }
    }

    tile4_row_bf16(static_cast<uint16_t*>(res0_vaddr), h_emb);
    std::memcpy(dec_ple_vaddr, h_ple, kHidden * 2);
    std::memcpy(dec_cos_vaddr, h_c, kRopeDim * 2);
    std::memcpy(dec_sin_vaddr, h_s, kRopeDim * 2);
    cpu_dsb_sy();

    if (!precomputed_ple_opt && compute_logits) {
      kick_speculative_prefetch(ple_prev[0], ple_prev[1]);
    }
    struct SpecCancelGuard {
      std::atomic<bool>* cancel;
      bool active;
      ~SpecCancelGuard() {
        if (active && cancel) cancel->store(true, std::memory_order_release);
      }
    } spec_guard{&spec_cancel, !precomputed_ple_opt && compute_logits};

    const int cb_in = conv_bank;
    const int cb_out = 1 - conv_bank;
    const int pb_in = ple_bank;
    const int pb_out = 1 - ple_bank;
    const uint16_t bf_zero = f32_to_bf16(0.0f);
    const uint16_t bf_neg = f32_to_bf16(-10000.0f);
    double select_us_total = 0.0;
    double gather_us_total = 0.0;

    if (use_ion_fast) {
      // === 64 GB ION-KV 1-Pass 11-Sync ShiftStage QSA Decode ===
      const int win_st = pick_stage_idx(0, kQsaBudget + kQsaGroup - 1);
      const int win2 = stage_wins[0][win_st];  // 2304
      if (win2 < kQsaBudget + kQsaGroup) return false;
      const int g_pad = qsa_score_configs[size_t(sc_st_1)].second;
      const size_t kv_pos_off = size_t(pos) * kKvRowBytes;
      const size_t tail_row_off = size_t(grp_row) * kHidden * 2u;
      const auto* sc_net = qsa_score_net;
      const auto& sc_s = sc_net->stages[sc_st_1];

      auto enqueue_qsa_grp_and_score = [&](int stg) -> bool {
        const auto* gnet = qsa_group_net[stg];
        const size_t cs_elem_b = qsa_group_cs_is_bf16 ? 2u : 4u;
        bm_device_mem_t q_for_score{};
        if (use_q1 && qsa_query_net[stg]) {
          auto mixed = view_mem(qsa_tail_mixed_buf[stg], tail_row_off, kHidden * 2u);
          return query_score(stg, g_pad, mixed, qsa_tail_cos_buf, qsa_tail_sin_buf,
                             ion_qsa_keys[stg], pf_qsa_scores_buf);
        }
        if (use_q1) {
          const auto& gst = gnet->stages[qsa_group_q1_stage];
          bm_tensor_t gins[3] = {
              make_t(view_mem(qsa_tail_mixed_buf[stg], tail_row_off, kHidden * 2u), gnet->input_dtypes[0], gst.input_shapes[0]),
              make_t(view_mem(qsa_tail_cos_buf, 0, kRopeDim * cs_elem_b), gnet->input_dtypes[1], gst.input_shapes[1]),
              make_t(view_mem(qsa_tail_sin_buf, 0, kRopeDim * cs_elem_b), gnet->input_dtypes[2], gst.input_shapes[2]),
          };
          bm_tensor_t gouts[2] = {
              make_t(view_mem(qsa_queries_dev, 0, 4u * 128u * 2u), gnet->output_dtypes[0], gst.output_shapes[0]),
              make_t(view_mem(qsa_comp_out_dev, 0, 128u * 2u), gnet->output_dtypes[1], gst.output_shapes[1]),
          };
          if (!launch(gnet, gins, gouts)) return false;
          q_for_score = view_mem(qsa_queries_dev, 0, 4u * 128u * 2u);
        } else {
          const auto& gst = gnet->stages[0];
          bm_device_mem_t comp_dst = (grp_row + 1 == kQsaGroup)
                                         ? view_mem(ion_qsa_keys[stg], size_t(grp_idx) * 128u * 2u, 128u * 2u)
                                         : view_mem(qsa_comp_out_dev, 0, 128u * 2u);
          bm_tensor_t gins[3] = {
              make_t(view_mem(qsa_tail_mixed_buf[stg], 0, 4u * kHidden * 2u), gnet->input_dtypes[0], gst.input_shapes[0]),
              make_t(view_mem(qsa_tail_cos_buf, 0, 4u * kRopeDim * cs_elem_b), gnet->input_dtypes[1], gst.input_shapes[1]),
              make_t(view_mem(qsa_tail_sin_buf, 0, 4u * kRopeDim * cs_elem_b), gnet->input_dtypes[2], gst.input_shapes[2]),
          };
          bm_tensor_t gouts[2] = {
              make_t(view_mem(qsa_queries_dev, 0, 4u * 4u * 128u * 2u), gnet->output_dtypes[0], gst.output_shapes[0]),
              make_t(comp_dst, gnet->output_dtypes[1], gst.output_shapes[1]),
          };
          if (!launch(gnet, gins, gouts)) return false;
          q_for_score = view_mem(qsa_queries_dev, size_t(grp_row) * 4u * 128u * 2u, 4u * 128u * 2u);
        }
        bm_tensor_t sins[2] = {
            make_t(q_for_score, sc_net->input_dtypes[0], sc_s.input_shapes[0]),
            make_t(view_mem(ion_qsa_keys[stg], 0, size_t(g_pad) * 128u * 2u),
                   sc_net->input_dtypes[1], sc_s.input_shapes[1]),
        };
        const size_t sc_elem_b = qsa_score_output_is_bf16 ? 2u : 4u;
        bm_tensor_t sout = make_t(view_mem(pf_qsa_scores_buf, 0, size_t(g_pad) * sc_elem_b),
                                  sc_net->output_dtypes[0], sc_s.output_shapes[0]);
        return launch(sc_net, sins, &sout);
      };

      // Guarantee unpopulated rows in the current 4-row block [pos .. align_up_4(pos+1)) are zeroed
      // before shift_head/shift_stage writes row pos and qsa_kv_gather gathers grp_idx.
      if (!ensure_ion_kv_zeroed_upto(pos + 1, pos)) return false;

      invalidate_dec_mask_cache();
      // Pre-write invariant QSA decode mask ONCE per token (saves 10x 4.6 KiB WC copies per token!)
      {
        uint16_t mask_row[kMaskStrideElems];
        for (int i = 0; i < kQsaBudget; ++i) mask_row[i] = bf_zero;
        for (int i = kQsaBudget; i < win2; ++i) mask_row[i] = bf_neg;
        if (grp_row < kQsaGroup - 1) {
          for (int r = 0; r <= grp_row; ++r) mask_row[kQsaBudget + r] = bf_zero;
        }
        std::memcpy(dec_mask_vaddr, mask_row, size_t(win2) * 2u);
        cpu_dsb_sy();
      }
      int32_t idx_513[kQsaTopGroups + 1];
      uint16_t* dec_mask_u16 = static_cast<uint16_t*>(dec_mask_vaddr);
      int overlap_sum = 0;
      int overlap_cnt = 0;

      auto select_and_stage_gather = [&](int stg) -> bool {
        const double ts0 = profile ? now_us() : 0.0;
        const size_t sc_elem_b = qsa_score_output_is_bf16 ? 2u : 4u;
        const size_t inv_b = std::min<size_t>(pf_qsa_scores_buf.size, align_64(size_t(complete) * sc_elem_b));
        if (bm_mem_invalidate_partial_device_mem(dev, &pf_qsa_scores_buf, 0,
                                                 static_cast<unsigned int>(inv_b)) != BM_SUCCESS) {
          return false;
        }
        if (qsa_score_output_is_bf16) {
          fast_top_k_sorted_bf16(static_cast<const uint16_t*>(pf_qsa_scores_vaddr), complete, kQsaTopGroups, idx_513);
        } else {
          fast_top_k_sorted(static_cast<const float*>(pf_qsa_scores_vaddr), complete, kQsaTopGroups, idx_513);
        }
        if (log_qsa_overlap && complete > kQsaTopGroups) {
          auto& prev = qsa_prev_top[stg];
          if (int(prev.size()) == kQsaTopGroups) {
            int i = 0, j = 0, common = 0;
            while (i < kQsaTopGroups && j < kQsaTopGroups) {
              if (prev[size_t(i)] == idx_513[j]) {
                ++common; ++i; ++j;
              } else if (prev[size_t(i)] < idx_513[j]) {
                ++i;
              } else {
                ++j;
              }
            }
            overlap_sum += common;
            ++overlap_cnt;
          }
          prev.assign(idx_513, idx_513 + kQsaTopGroups);
        }
        if (grp_row < kQsaGroup - 1) {
          idx_513[kQsaTopGroups] = grp_idx;
        } else if (idx_513[kQsaTopGroups - 1] == grp_idx) {
          // grp_idx == complete - 1 is ALREADY in top-512 (sorted last); all 4 rows incl. pos are in [2044..2047]!
          idx_513[kQsaTopGroups] = 0;
          dec_mask_u16[kQsaBudget + 3] = bf_neg;
        } else {
          // grp_idx not in top-512; include only self-token pos at slot 2048 + 3 = 2051!
          idx_513[kQsaTopGroups] = grp_idx;
          dec_mask_u16[kQsaBudget + 3] = bf_zero;
        }
        std::memcpy(qsa_kv_idx_vaddr, idx_513, sizeof(idx_513));
        cpu_dsb_sy();
        if (profile) select_us_total += (now_us() - ts0);
        return true;
      };

      ion_kv_dirty_rows = std::max(ion_kv_dirty_rows, pos + 1);
      // Burst 0: shift_head + qsa_group_3 + qsa_score(mq=1) -> sync 1
      if (!launch_shift_head(res_buf[0], res_buf[1], shift_qg_buf[0], shift_ainj_buf[0],
                             view_mem(ion_hk_arch[0], kv_pos_off, kKvRowBytes),
                             view_mem(ion_hv_arch[0], kv_pos_off, kKvRowBytes),
                             view_mem(qsa_tail_mixed_buf[0], tail_row_off, kHidden * 2u),
                             dec_cos_bf16, dec_sin_bf16, dec_ple_bf16,
                             cb_in, cb_out, pb_in, pb_out) ||
          !enqueue_qsa_grp_and_score(0) ||
          !sync_dev()) {
        return false;
      }

      bm_device_mem_t msk_view = view_mem(dec_mask_bf16, 0, size_t(win2) * 2u);
      const bool fused = qsa_shift_net[0] != nullptr;
      // Bursts 1..9: [qsa_kv_gather(s) + shift_stage(s) + qsa_group(s+1) + qsa_score(s+1)] -> sync
      for (int s = 0; s < kNumStages - 1; ++s) {
        if (!select_and_stage_gather(s)) return false;
        if ((!fused && !launch_qsa_kv_gather(s, s, kQsaTopGroups + 1, qsa_kv_idx_buf)) ||
            !launch_shift_stage(s, win_st,
                                res_buf[(s + 1) & 1], res_buf[s & 1],
                                shift_qg_buf[s & 1], shift_ainj_buf[s & 1],
                                shift_qg_buf[(s + 1) & 1], shift_ainj_buf[(s + 1) & 1],
                                view_mem(ion_hk_arch[s + 1], kv_pos_off, kKvRowBytes),
                                view_mem(ion_hv_arch[s + 1], kv_pos_off, kKvRowBytes),
                                view_mem(qsa_tail_mixed_buf[s + 1], tail_row_off, kHidden * 2u),
                                dec_cos_bf16, dec_sin_bf16, msk_view,
                                cb_in, cb_out, fused) ||
            !enqueue_qsa_grp_and_score(s + 1) ||
            !sync_dev()) {
          return false;
        }
      }

      // Burst 10: qsa_kv_gather(9) + shift_tail (+ lm_head) -> final sync
      if (!select_and_stage_gather(kNumStages - 1)) return false;
      if ((!fused && !launch_qsa_kv_gather(kNumStages - 1, kNumStages - 1, kQsaTopGroups + 1, qsa_kv_idx_buf)) ||
          !launch_shift_tail(win_st, res_buf[0], res_buf[1],
                             shift_qg_buf[1], shift_ainj_buf[1], msk_view, fused)) {
        return false;
      }
      if (compute_logits && !launch_lm_head(res_buf[1])) return false;
      if (!sync_dev()) return false;
      spec_cancel.store(true, std::memory_order_release);
      if (log_qsa_overlap && overlap_cnt > 0) {
        const double avg_common = double(overlap_sum) / double(overlap_cnt);
        std::fprintf(stderr,
                     "[q4f-overlap] pos=%d complete=%d avg_common=%.1f/%d (%.2f%%) avg_new=%.1f\n",
                     pos, complete, avg_common, kQsaTopGroups,
                     100.0 * avg_common / double(kQsaTopGroups),
                     double(kQsaTopGroups) - avg_common);
      }

      ion_kv_archived_len = pos + 1;
      if (grp_row + 1 == kQsaGroup) {
        qsa_groups_done = grp_idx + 1;
        ion_qsa_keys_synced = qsa_groups_done;
        hist_base = qsa_groups_done * kQsaGroup;
        // The whole group is in the key archive. As after batched prefill,
        // no mixed rows remain to fetch from the bounded dense history.
        host_hist_synced = hist_base;
        cos_hist.clear();
        sin_hist.clear();
        for (int s = 0; s < kNumStages; ++s) mixed_hist[s].clear();
        qsa_tail_valid_start = -1;
        qsa_tail_valid_rows = 0;
      } else {
        qsa_tail_valid_start = grp_start;
        qsa_tail_valid_rows = grp_row + 1;
      }
      conv_bank = cb_out;
      ple_bank = pb_out;
      length += 1;
      invalidate_qsa_slot_cache();

      bool ok = true;
      if (compute_logits) ok = read_logits_and_argmax(out_next, out_logits);
      if (profile) {
        std::fprintf(stderr,
                     "[q4f-prof] qsa_shift_ion pos=%d select_us=%.1f tot_us=%.1f\n",
                     pos, select_us_total, now_us() - t_step0);
      }
      return ok;
    }

    // === 32 GB Host-RAM Fallback: 1-Pass 11-Sync ShiftStage QSA Decode (0 2-pass recomputation!) ===
    invalidate_dec_mask_cache();
    std::vector<float> h4(4 * kHidden, 0.0f);
    std::vector<float> c4(4 * kRopeDim, 0.0f);
    std::vector<float> s4(4 * kRopeDim, 0.0f);
    for (int r = 0; r <= grp_row; ++r) {
      std::memcpy(c4.data() + r * kRopeDim, cos_hist.data() + size_t(local_grp_start + r) * kRopeDim, kRopeDim * 4);
      std::memcpy(s4.data() + r * kRopeDim, sin_hist.data() + size_t(local_grp_start + r) * kRopeDim, kRopeDim * 4);
    }
    float queries_4x4x128[4 * 4 * 128];
    float comp_key[128];
    int sel_groups_buf[kQsaTopGroups];
    uint16_t new_k_row[kKvRowElems];
    uint16_t new_v_row[kKvRowElems];
    uint16_t cur_mx[kHidden];
    std::vector<uint16_t> qsa_mask(max_stage_win, bf_neg);
    const int max_top_groups = std::min(kQsaTopGroups, max_stage_win / kQsaGroup);

    auto process_stage_kv_and_gather = [&](int s, int* out_win_st) -> bool {
      if (!read_cached(k_tmp_buf, k_tmp_vaddr, new_k_row, kKvRowBytes)) return false;
      if (!read_cached(v_tmp_buf, v_tmp_vaddr, new_v_row, kKvRowBytes)) return false;
      if (!read_cached(mixed_one_buf[s], mixed_one_vaddr[s], cur_mx, kHidden * 2)) return false;
      host_hk[s].append_row(new_k_row);
      host_hv[s].append_row(new_v_row);
      mixed_hist[s].insert(mixed_hist[s].end(), cur_mx, cur_mx + kHidden);

      std::fill(h4.begin(), h4.end(), 0.0f);
      for (int r = 0; r <= grp_row; ++r) {
        const uint16_t* src = mixed_hist[s].data() + size_t(local_grp_start + r) * kHidden;
        for (int k = 0; k < kHidden; ++k) h4[r * kHidden + k] = bf16_to_f32(src[k]);
      }
      if (!run_qsa_group(s, h4.data(), c4.data(), s4.data(), queries_4x4x128, comp_key)) return false;
      if (grp_row + 1 == kQsaGroup) {
        if (grp_idx >= qsa_max_groups) return false;
        ensure_qsa_compressed_rows(s, size_t(grp_idx + 1));
        std::memcpy(qsa_compressed[s].data() + size_t(grp_idx) * 128, comp_key, 128 * 4);
        sync_qsa_compressed_bf16(s, size_t(grp_idx), 1);
      }

      const double tsel0 = profile ? now_us() : 0.0;
      int n_grp = 0;
      if (!run_qsa_select_cpu_groups(s, queries_4x4x128 + grp_row * 4 * 128, pos + 1,
                                     sel_groups_buf, &n_grp, max_top_groups)) {
        return false;
      }
      if (profile) select_us_total += (now_us() - tsel0);

      const double tg0 = profile ? now_us() : 0.0;
      std::sort(sel_groups_buf, sel_groups_buf + n_grp);
      uint16_t* dst_k = static_cast<uint16_t*>(hk_vaddr[s]);
      uint16_t* dst_v = static_cast<uint16_t*>(hv_vaddr[s]);
      constexpr size_t kBlockBytes = size_t(kQsaGroup) * kKvRowBytes;
      auto copy_blk = [&](int lo, int hi) {
        for (int i = lo; i < hi; ++i) {
          const size_t g = size_t(sel_groups_buf[i]);
          const size_t off = size_t(i) * kQsaGroup * kKvRowElems;
          std::memcpy(dst_k + off, host_hk[s].block4_ptr(g), kBlockBytes);
          std::memcpy(dst_v + off, host_hv[s].block4_ptr(g), kBlockBytes);
        }
      };
      if (n_grp >= 64 && pool4.started && pool4.num_threads > 1) {
        pool4.run([&](int tid, int nt) { copy_blk((n_grp * tid) / nt, (n_grp * (tid + 1)) / nt); });
      } else {
        copy_blk(0, n_grp);
      }
      int n_kv_used = n_grp * kQsaGroup;
      if (grp_row < kQsaGroup - 1) {
        for (int r = 0; r <= grp_row; ++r) {
          const size_t off = size_t(n_kv_used + r) * kKvRowElems;
          std::memcpy(dst_k + off, host_hk[s].row_ptr(size_t(grp_start + r)), kKvRowBytes);
          std::memcpy(dst_v + off, host_hv[s].row_ptr(size_t(grp_start + r)), kKvRowBytes);
        }
        n_kv_used += (grp_row + 1);
      } else if (n_grp == 0 || sel_groups_buf[n_grp - 1] != grp_idx) {
        const size_t off = size_t(n_kv_used) * kKvRowElems;
        std::memcpy(dst_k + off, new_k_row, kKvRowBytes);
        std::memcpy(dst_v + off, new_v_row, kKvRowBytes);
        n_kv_used += 1;
      }
      const size_t fl_b = size_t(n_kv_used) * kKvRowBytes;
      if (!flush_cached(hk_buf[s], fl_b) || !flush_cached(hv_buf[s], fl_b)) return false;
      if (profile) gather_us_total += (now_us() - tg0);

      const int w_st = pick_stage_idx(s, std::max(0, n_kv_used - 1));
      const int win2 = stage_wins[s][w_st];
      qsa_mask.assign(size_t(win2), bf_neg);
      for (int i = 0; i < n_kv_used; ++i) qsa_mask[size_t(i)] = bf_zero;
      std::memcpy(dec_mask_vaddr, qsa_mask.data(), size_t(win2) * 2u);
      cpu_dsb_sy();
      *out_win_st = w_st;
      return true;
    };

    if (!launch_shift_head(res_buf[0], res_buf[1], shift_qg_buf[0], shift_ainj_buf[0],
                           k_tmp_buf, v_tmp_buf, mixed_one_buf[0],
                           dec_cos_bf16, dec_sin_bf16, dec_ple_bf16,
                           cb_in, cb_out, pb_in, pb_out) ||
        plan_.sync(dev) != BM_SUCCESS) {
      return false;
    }
    for (int s = 0; s < kNumStages - 1; ++s) {
      int w_st = 0;
      if (!process_stage_kv_and_gather(s, &w_st)) return false;
      const int win2 = stage_wins[s][w_st];
      if (!launch_shift_stage(s, w_st,
                              res_buf[(s + 1) & 1], res_buf[s & 1],
                              shift_qg_buf[s & 1], shift_ainj_buf[s & 1],
                              shift_qg_buf[(s + 1) & 1], shift_ainj_buf[(s + 1) & 1],
                              k_tmp_buf, v_tmp_buf, mixed_one_buf[s + 1],
                              dec_cos_bf16, dec_sin_bf16,
                              view_mem(dec_mask_bf16, 0, size_t(win2) * 2u),
                              cb_in, cb_out) ||
          plan_.sync(dev) != BM_SUCCESS) {
        return false;
      }
    }
    int tail_w_st = 0;
    if (!process_stage_kv_and_gather(kNumStages - 1, &tail_w_st)) return false;
    const int tail_win = stage_wins[kNumStages - 1][tail_w_st];
    if (!launch_shift_tail(tail_w_st, res_buf[0], res_buf[1],
                           shift_qg_buf[1], shift_ainj_buf[1],
                           view_mem(dec_mask_bf16, 0, size_t(tail_win) * 2u))) {
      return false;
    }
    if (compute_logits && !launch_lm_head(res_buf[1])) return false;
    if (plan_.sync(dev) != BM_SUCCESS) return false;
    spec_cancel.store(true, std::memory_order_release);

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
    invalidate_qsa_slot_cache();

    bool ok = true;
    if (compute_logits) ok = read_logits_and_argmax(out_next, out_logits);
    if (profile) {
      std::fprintf(stderr,
                   "[q4f-prof] qsa_shift_host pos=%d select_us=%.1f gather_us=%.1f tot_us=%.1f\n",
                   pos, select_us_total, gather_us_total, now_us() - t_step0);
    }
    return ok;
  }

  // Exact TPU QSA token step for pos >= 2051 up to capacity - 1 (131071):
  // Uses ShiftStage 1-Pass (ION-KV or Host fallback) when available, else legacy 2-Pass stage_0..9.
  bool step_one_qsa(int32_t tok, int patch, const float* img_embed_opt,
                    bool compute_logits, int* out_next, float* out_logits,
                    const uint16_t* precomputed_ple_opt = nullptr) {
    if (use_shift_stage) {
      return step_one_qsa_shift(tok, patch, img_embed_opt, compute_logits, out_next, out_logits, precomputed_ple_opt);
    }
    FgBusyGuard fg_guard(this);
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
        session_trans.record(older_t == eos_id ? -1 : older_t, prev_t == eos_id ? -1 : prev_t, tok);
      }
      uint16_t h_ple[kHidden];
      if (precomputed_ple_opt) {
        std::memcpy(h_ple, precomputed_ple_opt, kHidden * 2);
      } else {
        const double t_ple0 = now_us();
        // O5-3: Enable speculative PLE rescue tracking on QSA decode steps (matches decode_one_fast)
        if (!lookup_ple_token(tok, prev_t, older_t, h_ple, /*check_spec_rescue=*/true)) return false;
        ple_stats.last_decode_ple_us = now_us() - t_ple0;
        ple_stats.decode_steps += 1;
      }

      uint16_t h_emb[kHidden];
      if (patch >= 0 && img_embed_opt) {
        for (int k = 0; k < kHidden; ++k) h_emb[k] = f32_to_bf16(img_embed_opt[k]);
      } else {
        embed.lookup_bf16(tok, h_emb);
      }

      tile4_row_bf16(static_cast<uint16_t*>(res0_vaddr), h_emb);
      std::memcpy(dec_ple_vaddr, h_ple, kHidden * 2);
      std::memcpy(dec_cos_vaddr, h_c, kRopeDim * 2);
      std::memcpy(dec_sin_vaddr, h_s, kRopeDim * 2);
      cpu_dsb_sy();
      // O5-3: Overlap speculative PLE prefetch with the ~70 ms 10-stage QSA TPU decode step!
      // Only fire on interactive 1-token decode (!precomputed_ple_opt && compute_logits) so it never
      // contends with qsa_bg_th on bg_ple_io during multi-token QSA tail prefill.
      if (!precomputed_ple_opt && compute_logits) {
        kick_speculative_prefetch(ple_prev[0], ple_prev[1]);
      }
    } else {
      if (!launch_text_pos(static_cast<float>(position), static_cast<float>(patch)) || plan_.sync(dev) != BM_SUCCESS) return false;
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
        if (!launch_ple_quad_stage(0, dec_ple_bf16) || plan_.sync(dev) != BM_SUCCESS) return false;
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
          if (!launch(embed_net, &in0, &out0) || plan_.sync(dev) != BM_SUCCESS) return false;
        }
        {
          const auto& st = ple_ids_net->stages[0];
          bm_tensor_t in0 = make_t(ple_win_dev, ple_ids_net->input_dtypes[0], st.input_shapes[0]);
          bm_tensor_t out0 = make_t(ple_ids_out_dev, ple_ids_net->output_dtypes[0], st.output_shapes[0]);
          if (!launch(ple_ids_net, &in0, &out0) || plan_.sync(dev) != BM_SUCCESS) return false;
        }
        int32_t ids_16x8[16 * 8];
        float f_emb[kHidden], f_lex[kHidden];
        if (bm_memcpy_d2s_partial(dev, ids_16x8, ple_ids_out_dev, 16 * 8 * 4) != BM_SUCCESS) return false;
        if (bm_memcpy_d2s_partial(dev, f_emb, embed_out_dev, kHidden * 4) != BM_SUCCESS) return false;
        if (!launch_ple_after_ids_d2s(ids_16x8) || plan_.sync(dev) != BM_SUCCESS) return false;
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

    struct SpecCancelGuard {
      std::atomic<bool>* cancel;
      bool active;
      ~SpecCancelGuard() {
        if (active && cancel) cancel->store(true, std::memory_order_release);
      }
    } spec_guard{&spec_cancel, !precomputed_ple_opt && compute_logits && use_cpu_ple && use_cpu_embed && use_cpu_rope};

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
    int sel_groups_buf[kQsaTopGroups];
    std::vector<int> selected;
    selected.reserve(kQsaSelectOut);
    std::vector<uint16_t> qsa_mask(max_stage_win + 1, bf_neg);
    uint16_t new_k_row[kKvRowElems];
    uint16_t new_v_row[kKvRowElems];
    double select_us_total = 0.0;
    double gather_us_total = 0.0;
    double arch_us_total = 0.0;
    int dirty_blocks_total = 0;
    const int max_top_groups = std::min(kQsaTopGroups, max_stage_win / kQsaGroup);

    for (int s = 0; s < kNumStages; ++s) {
      for (int j = 0; j < kLinearPerStage; ++j) {
        if (bm_memcpy_d2d_byte(dev, rec_backup[j], 0, rec_buf[s * 3 + j], 0, kRecElems * 2) != BM_SUCCESS) {
          return false;
        }
      }
      if (plan_.sync(dev) != BM_SUCCESS) return false;
      std::memcpy(dec_mask_vaddr, pass1_mask.data(), size_t(pass1_win + 1) * 2);
      cpu_dsb_sy();
      if (!launch_stage_kv(s, pass1_st, k_tmp_buf, v_tmp_buf,
                           res_buf[s & 1], res_buf[(s + 1) & 1],
                           dec_cos_bf16, dec_sin_bf16, dec_mask_bf16,
                           mixed_one_buf[s], dec_ple_bf16,
                           cb_in, cb_out, pb_in, pb_out) ||
          plan_.sync(dev) != BM_SUCCESS) {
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
        ensure_qsa_compressed_rows(s, size_t(grp_idx + 1));
        std::memcpy(qsa_compressed[s].data() + size_t(grp_idx) * 128, comp_key, 128 * 4);
        sync_qsa_compressed_bf16(s, size_t(grp_idx), 1);
      }

      const int count_sel = pos + 1;
      const int complete = count_sel / kQsaGroup;
      int n_grp = 0;
      const double tsel0 = profile ? now_us() : 0.0;
      if (use_tpu_qsa_select) {
        if (!run_qsa_select(s, queries_4x4x128 + grp_row * 4 * 128, count_sel, qsa_indices)) return false;
        if (use_incr_qsa_gather) {
          // Extract unique complete group IDs from TPU qsa_select output
          int last_g = -1;
          for (int i = 0; i < kQsaSelectOut; ++i) {
            const int idx = qsa_indices[i];
            if (idx < 0 || idx >= complete * kQsaGroup) continue;
            const int g = idx / kQsaGroup;
            if (g == last_g) continue;
            bool dup = false;
            for (int k = 0; k < n_grp; ++k) {
              if (sel_groups_buf[k] == g) {
                dup = true;
                break;
              }
            }
            if (!dup && n_grp < max_top_groups) {
              sel_groups_buf[n_grp++] = g;
              last_g = g;
            }
          }
        }
      } else {
        if (!run_qsa_select_cpu_groups(s, queries_4x4x128 + grp_row * 4 * 128, count_sel,
                                       sel_groups_buf, &n_grp, max_top_groups)) {
          return false;
        }
      }
      if (profile) select_us_total += (now_us() - tsel0);

      // Zero-copy Cached ION mmap Gather from paged Host-RAM 128K KV archive -> hk_vaddr[s]/hv_vaddr[s]
      const double tg0 = profile ? now_us() : 0.0;
      uint16_t* dst_k = static_cast<uint16_t*>(hk_vaddr[s]);
      uint16_t* dst_v = static_cast<uint16_t*>(hv_vaddr[s]);
      int n_kv_used = 0;
      int partial_masked_row = -1;

      if (use_incr_qsa_gather) {
        if (qsa_group_to_slot[s].size() < size_t(qsa_max_groups)) {
          qsa_group_to_slot[s].assign(size_t(qsa_max_groups), int16_t(-1));
          qsa_slot_valid[s] = false;
          std::fill(std::begin(qsa_slot_group[s]), std::end(qsa_slot_group[s]), -1);
        }
        uint8_t keep_slot[kQsaTopGroups]{};
        int new_groups[kQsaTopGroups];
        int n_new = 0;
        const bool have_cache = qsa_slot_valid[s];
        if (!have_cache && n_grp > 1) {
          // Cold slot fill (step 0 after prefill/reset/restore): sort ascending for exact row-order parity
          // with full sorted gather and cleaner spatial locality on subsequent incremental steps.
          std::sort(sel_groups_buf, sel_groups_buf + n_grp);
        }
        for (int i = 0; i < n_grp; ++i) {
          const int g = sel_groups_buf[i];
          const bool is_partial_3row = (grp_row + 1 == kQsaGroup && g == grp_idx);
          const int sl = (have_cache && !is_partial_3row) ? int(qsa_group_to_slot[s][size_t(g)]) : -1;
          if (sl >= 0 && sl < n_grp && qsa_slot_group[s][sl] == g) {
            keep_slot[sl] = 1;
          } else {
            new_groups[n_new++] = g;
          }
        }
        qsa_slot_any_valid = true;
        for (int sl = 0; sl < kQsaTopGroups; ++sl) {
          if (sl >= n_grp || !keep_slot[sl]) {
            const int old_g = qsa_slot_group[s][sl];
            if (old_g >= 0) {
              qsa_group_to_slot[s][size_t(old_g)] = int16_t(-1);
              qsa_slot_group[s][sl] = -1;
            }
          }
        }
        struct DirtyBlock {
          int slot;
          int group;
          bool partial3;
        };
        DirtyBlock dirty[kQsaTopGroups];
        int n_dirty = 0;
        int ni = 0;
        for (int sl = 0; sl < n_grp && ni < n_new; ++sl) {
          if (keep_slot[sl]) continue;
          const int g = new_groups[ni++];
          const bool p3 = (grp_row + 1 == kQsaGroup && g == grp_idx);
          dirty[n_dirty++] = DirtyBlock{sl, g, p3};
          if (!p3) {
            qsa_slot_group[s][sl] = g;
            qsa_group_to_slot[s][size_t(g)] = int16_t(sl);
          } else {
            // Row 4*g + 3 == pos is NOT yet archived; mask it and leave slot uncached so pos+1 copies all 4 rows.
            qsa_slot_group[s][sl] = -1;
            partial_masked_row = sl * kQsaGroup + 3;
          }
        }
        dirty_blocks_total += n_dirty;

        auto copy_dirty_range = [&](int lo, int hi) {
          constexpr size_t kBlockBytes = size_t(kQsaGroup) * kKvRowBytes;
          for (int di = lo; di < hi; ++di) {
            const auto& db = dirty[di];
            const size_t dst_off = size_t(db.slot) * kQsaGroup * kKvRowElems;
            if (!db.partial3) {
              std::memcpy(dst_k + dst_off, host_hk[s].block4_ptr(size_t(db.group)), kBlockBytes);
              std::memcpy(dst_v + dst_off, host_hv[s].block4_ptr(size_t(db.group)), kBlockBytes);
            } else {
              std::memcpy(dst_k + dst_off, host_hk[s].block4_ptr(size_t(db.group)), 3u * kKvRowBytes);
              std::memcpy(dst_v + dst_off, host_hv[s].block4_ptr(size_t(db.group)), 3u * kKvRowBytes);
              std::memset(dst_k + dst_off + 3u * kKvRowElems, 0, kKvRowBytes);
              std::memset(dst_v + dst_off + 3u * kKvRowElems, 0, kKvRowBytes);
            }
          }
        };
        if (n_dirty >= 32 && pool4.started && pool4.num_threads > 1) {
          pool4.run([&](int tid, int nt) {
            copy_dirty_range((n_dirty * tid) / nt, (n_dirty * (tid + 1)) / nt);
          });
        } else {
          copy_dirty_range(0, n_dirty);
        }

        const int tail_start = complete * kQsaGroup;
        const int n_tail = std::min(std::max(0, pos - tail_start),
                                    std::max(0, max_stage_win - n_grp * kQsaGroup));
        for (int ti = 0; ti < n_tail; ++ti) {
          const size_t dst_off = size_t(n_grp * kQsaGroup + ti) * kKvRowElems;
          std::memcpy(dst_k + dst_off, host_hk[s].row_ptr(size_t(tail_start + ti)), kKvRowBytes);
          std::memcpy(dst_v + dst_off, host_hv[s].row_ptr(size_t(tail_start + ti)), kKvRowBytes);
        }
        n_kv_used = n_grp * kQsaGroup + n_tail;

        // Selective Cached ION flush: coalesce dirty slot runs (gap <= 16 slots) and flush K/V in parallel!
        if (n_dirty > 0 || n_tail > 0) {
          struct FlushSpan {
            size_t off;
            size_t len;
          };
          FlushSpan spans[32];
          int n_spans = 0;
          constexpr size_t kSlotBytes = size_t(kQsaGroup) * kKvRowBytes;
          if (n_dirty > 0) {
            int r_lo = dirty[0].slot;
            int r_hi = dirty[0].slot + 1;
            for (int di = 1; di < n_dirty; ++di) {
              const int sl = dirty[di].slot;
              if (sl <= r_hi + 16 || n_spans + 2 >= 32) {
                if (sl + 1 > r_hi) r_hi = sl + 1;
              } else {
                spans[n_spans++] = FlushSpan{size_t(r_lo) * kSlotBytes, size_t(r_hi - r_lo) * kSlotBytes};
                r_lo = sl;
                r_hi = sl + 1;
              }
            }
            spans[n_spans++] = FlushSpan{size_t(r_lo) * kSlotBytes, size_t(r_hi - r_lo) * kSlotBytes};
          }
          if (n_tail > 0) {
            const size_t t_off = size_t(n_grp * kQsaGroup) * kKvRowBytes;
            const size_t t_end = size_t(n_kv_used) * kKvRowBytes;
            if (n_spans > 0 && spans[n_spans - 1].off + spans[n_spans - 1].len + 16u * kSlotBytes >= t_off) {
              spans[n_spans - 1].len = t_end - spans[n_spans - 1].off;
            } else {
              spans[n_spans++] = FlushSpan{t_off, t_end - t_off};
            }
          }
          size_t tot_fl = 0;
          for (int si = 0; si < n_spans; ++si) tot_fl += spans[si].len;
          if (tot_fl >= (256u << 10) && pool4.started && pool4.num_threads >= 2) {
            std::atomic<bool> ok_fl{true};
            pool4.run_n(2, [&](int tid, int /*nt*/) {
              bm_device_mem_t& buf = (tid == 0) ? hk_buf[s] : hv_buf[s];
              for (int si = 0; si < n_spans; ++si) {
                if (!flush_cached(buf, spans[si].len, spans[si].off)) {
                  ok_fl.store(false, std::memory_order_relaxed);
                  return;
                }
              }
            });
            if (!ok_fl.load(std::memory_order_relaxed)) return false;
          } else {
            for (int si = 0; si < n_spans; ++si) {
              if (!flush_cached(hk_buf[s], spans[si].len, spans[si].off)) return false;
              if (!flush_cached(hv_buf[s], spans[si].len, spans[si].off)) return false;
            }
          }
        }
        qsa_slot_valid[s] = true;
        qsa_slot_any_valid = true;
      } else {
        // Full sorted gather fallback (CV_Q4F_NO_INCR_QSA_GATHER=1 for A/B)
        selected.clear();
        if (use_tpu_qsa_select) {
          for (int i = 0; i < kQsaSelectOut; ++i) {
            const int idx = qsa_indices[i];
            if (idx >= 0 && idx < pos) selected.push_back(idx);
          }
          std::sort(selected.begin(), selected.end());
          selected.erase(std::unique(selected.begin(), selected.end()), selected.end());
        } else {
          std::sort(sel_groups_buf, sel_groups_buf + n_grp);
          for (int i = 0; i < n_grp; ++i) {
            const int base_r = sel_groups_buf[i] * kQsaGroup;
            for (int r = 0; r < kQsaGroup; ++r) {
              if (base_r + r < pos) selected.push_back(base_r + r);
            }
          }
          for (int r = complete * kQsaGroup; r < pos; ++r) selected.push_back(r);
        }
        if (static_cast<int>(selected.size()) > max_stage_win) {
          selected.resize(size_t(max_stage_win));
        }
        n_kv_used = static_cast<int>(selected.size());
        auto copy_full_range = [&](int lo, int hi) {
          for (int i = lo; i < hi; ++i) {
            const size_t dst_off = size_t(i) * kKvRowElems;
            std::memcpy(dst_k + dst_off, host_hk[s].row_ptr(size_t(selected[size_t(i)])), kKvRowBytes);
            std::memcpy(dst_v + dst_off, host_hv[s].row_ptr(size_t(selected[size_t(i)])), kKvRowBytes);
          }
        };
        if (n_kv_used >= 128 && pool4.started && pool4.num_threads > 1) {
          pool4.run([&](int tid, int nt) {
            copy_full_range((n_kv_used * tid) / nt, (n_kv_used * (tid + 1)) / nt);
          });
        } else {
          copy_full_range(0, n_kv_used);
        }
        if (n_kv_used > 0) {
          const size_t gather_bytes = size_t(n_kv_used) * kKvRowBytes;
          if (!flush_cached(hk_buf[s], gather_bytes)) return false;
          if (!flush_cached(hv_buf[s], gather_bytes)) return false;
        }
      }
      if (profile) gather_us_total += (now_us() - tg0);

      const int pass2_st = pick_stage_idx(s, n_kv_used);
      const int win2 = stage_wins[s][pass2_st];
      qsa_mask.assign(size_t(win2 + 1), bf_neg);
      for (int i = 0; i < n_kv_used; ++i) qsa_mask[size_t(i)] = bf_zero;
      if (partial_masked_row >= 0 && partial_masked_row < win2) {
        qsa_mask[size_t(partial_masked_row)] = bf_neg;
      }
      qsa_mask[size_t(win2)] = bf_zero;

      for (int j = 0; j < kLinearPerStage; ++j) {
        if (bm_memcpy_d2d_byte(dev, rec_buf[s * 3 + j], 0, rec_backup[j], 0, kRecElems * 2) != BM_SUCCESS) {
          return false;
        }
      }
      if (plan_.sync(dev) != BM_SUCCESS) return false;
      std::memcpy(dec_mask_vaddr, qsa_mask.data(), size_t(win2 + 1) * 2);
      cpu_dsb_sy();
      if (!launch_stage_kv(s, pass2_st, k_tmp_buf, v_tmp_buf,
                           res_buf[s & 1], res_buf[(s + 1) & 1],
                           dec_cos_bf16, dec_sin_bf16, dec_mask_bf16,
                           mixed_one_buf[s], dec_ple_bf16,
                           cb_in, cb_out, pb_in, pb_out) ||
          plan_.sync(dev) != BM_SUCCESS) {
        return false;
      }
      if (!read_cached(k_tmp_buf, k_tmp_vaddr, new_k_row, kKvRowBytes)) return false;
      if (!read_cached(v_tmp_buf, v_tmp_vaddr, new_v_row, kKvRowBytes)) return false;
      const double ta0 = profile ? now_us() : 0.0;
      host_hk[s].append_row(new_k_row);
      host_hv[s].append_row(new_v_row);
      if (profile) arch_us_total += (now_us() - ta0);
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
      if (!launch_lm_head(res_buf[kNumStages & 1]) || plan_.sync(dev) != BM_SUCCESS) {
        spec_cancel.store(true, std::memory_order_release);
        return false;
      }
      spec_cancel.store(true, std::memory_order_release);
      ok = read_logits_and_argmax(out_next, out_logits);
    } else {
      spec_cancel.store(true, std::memory_order_release);
    }
    if (profile) {
      std::fprintf(stderr,
                   "[q4f-prof] qsa pos=%d select_us=%.1f gather_us=%.1f arch_us=%.1f dirty=%d/%d tot_us=%.1f\n",
                   pos, select_us_total, gather_us_total, arch_us_total,
                   dirty_blocks_total, kNumStages * max_top_groups, now_us() - t_step0);
    }
    return ok;
  }

  // A cohort owns packed recurrent/conv state only while its lane order
  // remains stable. KV rows and QSA keys always belong to the original slot.
  static constexpr int kMaxBatch = 8;
  struct Batch {
    const bm_net_info_t* graph[kMaxBatch + 1][12]{};
    const bm_net_info_t* scatter[kMaxBatch + 1]{};
    int limit = 4;
    bm_device_mem_t packed_rows{};
    const bm_net_info_t* fa[4]{};
    const bm_net_info_t* pair_fa = nullptr;
    const bm_net_info_t* pair_sparse = nullptr;
    bool enabled = false;
    int count = 0, bank = 0;
    int ids[kMaxBatch]{};
    bm_device_mem_t rec[kNumLinear]{}, conv[2][kNumStages]{}, hist[2]{};
    bm_device_mem_t res[2]{}, qg[2]{}, inj[2]{}, attn{}, dummy{}, ple{}, cos{}, sin{};
    bm_device_mem_t mask[kMaxBatch]{}, score[kMaxBatch]{}, index[kMaxBatch]{}, tc[kMaxBatch]{}, ts[kMaxBatch]{};
    void *m[kMaxBatch]{}, *sc[kMaxBatch]{}, *ix[kMaxBatch]{}, *c[kMaxBatch]{}, *s[kMaxBatch]{};
    bm_device_mem_t logits[cv84x6::kMaxCores]{}, values{}, indices{};
    void *val{}, *idx{};
  } cb;
  static constexpr size_t cb_conv = size_t(kLinearPerStage) * kConvDim * kConvK * 2;
  static constexpr size_t cb_hist = size_t(kPleHistCols) * kResDim * 2;
  static constexpr size_t cb_rec = kRecElems * 2u;

  // Packed recurrent state is updated in place. Check shapes before binding
  // any lane views, including separate KV outputs on the narrow graphs.
  static bool valid_batch_shift(const bm_net_info_t* n, int b, int stage) {
    if (!n || n->is_dynamic || n->addr_mode != ADDR_MODE_IO_TAG || n->stage_num != 1) return false;
    const auto& st = n->stages[0];
    int ni = 0, no = 0;
    auto in = [&](std::initializer_list<int> dims) {
      return ni < n->input_num && n->input_dtypes[ni] == BM_BFLOAT16 &&
             shape(st.input_shapes[ni++], dims);
    };
    auto out = [&](std::initializer_list<int> dims) {
      return no < n->output_num && n->output_dtypes[no] == BM_BFLOAT16 &&
             shape(st.output_shapes[no++], dims);
    };
    if (!in({b, 1, kResDim}) || !out({b, 1, kResDim})) return false;
    if (stage && (!in({b, 1, kResDim}) || !in({b, 1, 4}) || !in({b, 1, 4096}))) return false;
    if (stage < kNumStages) {
      if (!in({3*b, 4, 8192}) || !out({3*b, 4, 8192}) || !out({b, 1, kResDim})) return false;
      for (int i = 0; i < 3; ++i) if (!in({b, 32, 128, 128})) return false;
      if (!in({b, 1, 1, 64}) || !in({b, 1, 1, 64})) return false;
      const int rows = b > 4 ? b : 1;
      for (int i = 0; i < 2*b; i += rows) if (!out({rows, 1, 2, 256})) return false;
      if (!out({b, 1, 4})) return false;
      if (!stage && (!in({b, 1, kHidden}) || !in({b, 9, kResDim}) || !out({b, 9, kResDim})))
        return false;
      for (int i = 0; i < b; i += rows) if (!out({rows, 1, kHidden})) return false;
    }
    return ni == n->input_num && no == n->output_num;
  }

  bool init_batch(const std::unordered_set<std::string>& names) {
    if (!use_shift_stage || !use_cpu_ple || !use_cpu_embed || !use_cpu_rope || !use_lm_argmax ||
        !ion_kv_default_enabled || !qsa_score_is_bf16 || !qsa_group_is_bf16 || !qsa_kv_gather_net)
      return true;
    auto get = [&](const std::string& name, int ni, int no) -> const bm_net_info_t* {
      const auto* n = names.count(name) ? bmrt_get_network_info(rt, name.c_str()) : nullptr;
      if (!n || n->input_num != ni || n->output_num != no || n->stage_num != 1) return nullptr;
      return n;
    };
    int w = 0;
    for (int win : {64, 128, 512, 2304}) {
      cb.fa[w] = get("qwen4_cb_fa_" + std::to_string(win), 4, 1);
      if (!cb.fa[w++]) return true;
    }
    for (bool sparse : {false, true}) {
      const char* name = sparse ? "qwen4_pair_qsa_fa" : "qwen4_pair_fa";
      if (!names.count(name)) continue;
      if (sparse && !qsa_fa_net) return false;
      const auto* net = bmrt_get_network_info(rt, name);
      const int stride = sparse ? 5 : 4;
      const int count = sparse ? int(qsa_kv_gather_arch_groups.size()) : 4;
      if (!net || net->input_num != stride * 2 || net->output_num != 2 || net->stage_num != count ||
          net->is_dynamic || net->addr_mode != ADDR_MODE_IO_TAG || net->core_num != plan_.cores()) return false;
      constexpr int windows[] = {64, 128, 512, 2304};
      for (int j = 0; j < count; ++j) {
        const auto& st = net->stages[j];
        const int win = sparse ? 2304 : windows[j];
        for (int i = 0; i < 2; ++i) {
          const auto* x = st.input_shapes + i * stride;
          const auto* dt = net->input_dtypes + i * stride;
          for (int k = 0; k < 4; ++k) if (dt[k] != BM_BFLOAT16) return false;
          if (!shape(x[0], {1, 1, 16, 256}) || !shape(x[3], {1, 1, 1, win}) ||
              net->output_dtypes[i] != BM_BFLOAT16 || !shape(st.output_shapes[i], {1, 1, 4096}))
            return false;
          if (sparse) {
            const int g = qsa_kv_gather_arch_groups[j];
            if (!shape(x[1], {g, 2048}) || !shape(x[2], {g, 2048}) ||
                dt[4] != BM_INT32 || !shape(x[4], {kQsaTopGroups + 1})) return false;
          } else if (!shape(x[1], {1, win, 2, 256}) || !shape(x[2], {1, win, 2, 256})) {
            return false;
          }
        }
      }
      (sparse ? cb.pair_sparse : cb.pair_fa) = net;
    }
    const bool explicit_three = names.count("qwen4_cb_shift_head_b3");
    for (int b = 2; b <= kMaxBatch; ++b) {
      const auto suffix = "_b" + std::to_string(b);
      if (b == 3 && !explicit_three) continue;  // 169-net volume pads B=3 to B=4.
      if (b > 4) {
        if (!names.count("qwen4_cb_shift_head" + suffix)) continue;
        if (!explicit_three || b != cb.limit + 1) return false;
        const auto* n = get("qwen4_cb_scatter" + suffix, 1, 3 * b);
        if (!n || n->is_dynamic || n->addr_mode != ADDR_MODE_IO_TAG ||
            n->input_dtypes[0] != BM_BFLOAT16) return false;
        const auto& x = n->stages[0].input_shapes[0];
        if (x.num_dims != 2 || x.dims[0] != b || x.dims[1] != 3072) return false;
        for (int i = 0; i < 3 * b; ++i) {
          const auto& y = n->stages[0].output_shapes[i];
          if (n->output_dtypes[i] != BM_BFLOAT16 || y.num_dims != 2 ||
              y.dims[0] != 1 || y.dims[1] != (i < 2 * b ? 512 : 2048)) return false;
        }
        cb.scatter[b] = n;
        cb.limit = b;
      }
      auto& g = cb.graph[b];
      const int rows = b > 4 ? 3 : 3 * b;
      g[0] = get("qwen4_cb_shift_head" + suffix, 9, 5 + rows);
      for (int s = 0; s < 9; ++s)
        g[s + 1] = get("qwen4_cb_shift_stage_" + std::to_string(s) + suffix, 10, 4 + rows);
      g[10] = get("qwen4_cb_shift_tail" + suffix, 4, 1);
      g[11] = get("qwen4_cb_lm_head" + suffix, 1, shards + 2);
      if (!cv84x6::valid_lm_head(g[11], b, kResDim, lm_chunk, false, true)) return !explicit_three;
      for (int i = 0; i <= kNumStages; ++i) {
        if (!g[i]) return !explicit_three;
        if (explicit_three && !valid_batch_shift(g[i], b, i)) return false;
      }
    }
    const auto avail = read_ion_npu_free_bytes();
    if (avail && avail < (512ull << 20)) return true;
    const auto nm = owned_mems.size(), nv = owned_mapped.size();
    if (allocate_batch()) {
      cb.enabled = true;
    } else {
      // The batch workspace is optional, including on a fragmented 32 GB board.
      while (owned_mapped.size() > nv) {
        const auto& m = owned_mapped.back();
        bm_mem_unmap_device_mem(dev, m.vaddr, static_cast<int>(m.map_size));
        bm_free_device(dev, m.mem);
        owned_mapped.pop_back();
      }
      while (owned_mems.size() > nm) {
        bm_free_device(dev, owned_mems.back());
        owned_mems.pop_back();
      }
      cb = Batch{};
    }
    return true;
  }

  bool allocate_batch() {
    const size_t b = cb.limit;
    if (b > 4 && !alloc(&cb.packed_rows, b * 6144)) return false;
    // The direct-view volume never runs prefill while a packed batch
    // owns its recurrent state. append/reset/restore flush that state to
    // the slots and synchronize first. Repack every active lane on entry.
    // These PF outputs are overwritten before use (Y is CPU-read-only,
    // invalidated after TPU writes). Exclude every zero-padded input,
    // persistent slot buffer and live alias, including pf_q_buf = GDN V.
    const size_t layer = b * cb_rec;
    int next = 0;
    if (exp_direct && use_decoupled_pf && use_batched_prefill && cb.graph[3][0]) {
      for (auto bank : {pf_res_buf2, pf_ple_hist_scratch[0], pf_gdn_q_buf, pf_gdn_k_buf,
                        pf_gdn_v_buf, pf_gate_buf, pf_exp_y_buf[0], pf_exp_y_buf[1]}) {
        const size_t size = bm_mem_get_device_size(bank);
        for (size_t off = 0; next < kNumLinear && off + layer <= size; off += layer)
          cb.rec[next++] = view_mem(bank, off, layer);
      }
    }
    for (; next < kNumLinear; ++next)
      if (!alloc(&cb.rec[next], layer)) return false;
    for (int i = 0; i < 2; ++i) {
      for (auto& x : cb.conv[i])
        if (!alloc(&x, b * cb_conv)) return false;
      if (!alloc(&cb.hist[i], b * cb_hist) || !alloc(&cb.res[i], b * kResDim * 2) ||
          !alloc(&cb.qg[i], b * 8192 * 2) || !alloc(&cb.inj[i], 64))
        return false;
    }
    for (size_t i = 0; i < b; ++i) {
      if (!alloc_mapped(&cb.mask[i], &cb.m[i], 2304 * 2, false) ||
          !alloc_mapped(&cb.score[i], &cb.sc[i], 32768 * 4, true) ||
          !alloc_mapped(&cb.index[i], &cb.ix[i], (kQsaTopGroups + 1) * 4, false) ||
          !alloc_mapped(&cb.tc[i], &cb.c[i], 4 * kRopeDim * 4, false) ||
          !alloc_mapped(&cb.ts[i], &cb.s[i], 4 * kRopeDim * 4, false))
        return false;
    }
    for (int i = 0; i < shards; ++i)
      if (!alloc(&cb.logits[i], b * lm_chunk * 2)) return false;
    if (!alloc(&cb.attn, b * 4096 * 2) || !alloc(&cb.ple, b * kHidden * 2) ||
        !alloc(&cb.cos, b * kRopeDim * 2) || !alloc(&cb.sin, b * kRopeDim * 2) || !alloc(&cb.dummy, 8192) ||
        !alloc_mapped(&cb.values, &cb.val, winner_bytes(b), true) || !alloc_mapped(&cb.indices, &cb.idx, winner_bytes(b), true))
      return false;
    return true;
  }

  bool transfer_batch_state(int lane, bool pack) {
    auto copy = [&](bm_device_mem_t batch, bm_device_mem_t single, size_t bytes) {
      const unsigned off = static_cast<unsigned>(lane * bytes);
      return (pack ? bm_memcpy_d2d_byte(dev, batch, off, single, 0, bytes)
                   : bm_memcpy_d2d_byte(dev, single, 0, batch, off, bytes)) == BM_SUCCESS;
    };
    for (int l = 0; l < kNumLinear; ++l)
      if (!copy(cb.rec[l], rec_buf[l], cb_rec)) return false;
    for (int s = 0; s < kNumStages; ++s)
      if (!copy(cb.conv[cb.bank][s], conv_stage_buf[conv_bank][s], cb_conv)) return false;
    return copy(cb.hist[cb.bank], ple_hist_buf[ple_bank], cb_hist);
  }

  // Keep live slots in their original lanes, even when a neighbour
  // retires or the graph width changes. Return only the displaced state
  // to the slots. Mark holes *before* repacking so a failed copy cannot
  // turn a partially written lane into a source during the next flush.
  bool flush_batch(int count = 0, const int* ids = nullptr) {
    if (!cb.count) return true;
    const int saved = active_slot_id;
    const int common = std::min(cb.count, count);
    bool copied = false;
    for (int i = 0; i < cb.count; ++i) {
      if (cb.ids[i] < 0 || (i < common && ids[i] == cb.ids[i])) continue;
      if (!select_session(cb.ids[i]) || !transfer_batch_state(i, false)) return false;
      copied = true;
    }
    if (copied && (!sync_dev() || !select_session(saved))) return false;
    cb.count = common;
    for (int i = 0; i < common; ++i)
      if (ids[i] != cb.ids[i]) cb.ids[i] = -1;
    return true;
  }

  bool release_session(int slot_id) {
    if (!cb.graph[3][0]) return flush_batch() && destroy_session(slot_id);
    // step_batch is synchronous. The departing slot will never need its
    // packed state again, and the other lanes still own theirs.
    if (!destroy_session(slot_id)) return false;
    for (int i = 0; i < cb.count; ++i)
      if (cb.ids[i] == slot_id) cb.ids[i] = -1;
    return true;
  }

  struct DecodeLane {
    int pos, win, score_stage, prev, older;
    int gather_stage;
    bm_device_mem_t k[kNumStages], v[kNumStages], mixed[kNumStages];
    bm_device_mem_t tail[kNumStages], keys[kNumStages], hk[kNumStages], hv[kNumStages];
    bm_device_mem_t arch_k[kNumStages], arch_v[kNumStages];
    bool sparse() const { return pos >= kQsaExactThreshold; }
    int row() const { return pos % kQsaGroup; }
    int complete() const { return (pos + 1) / kQsaGroup; }
  };

  // Prepare metadata before launching any of the shared graphs. The
  // per-slot archive check also handles a just-completed dense prefix.
  bool prepare_lane(int i, DecodeLane& l) {
    l.pos = length;
    l.prev = ple_prev[1];
    l.older = ple_prev[0];
    l.win = l.sparse() ? 2304 : stage_wins[0][pick_stage_idx(0, length)];
    if (l.sparse()) {
      l.score_stage = pick_qsa_score_stage(1, l.complete());
      if (l.score_stage < 0 || !ensure_ion_kv_archived(1) || !ion_kv_active ||
          ion_qsa_keys_cap < qsa_score_configs[l.score_stage].second)
        return false;
      l.gather_stage = pick_qsa_kv_gather_stage(ion_kv_groups_cap, kQsaTopGroups + 1);
      if (l.gather_stage < 0) return false;
      const int g = length / kQsaGroup;
      if (qsa_groups_done < g) {
        if (!prepare_ion_qsa_history()) return false;
      } else if (l.row() && (qsa_tail_valid_start != g * 4 || qsa_tail_valid_rows < l.row())) {
        if (!ensure_host_hist_synced()) return false;
      }
      if (!ensure_ion_qsa_keys_synced() || !ensure_qsa_tail_mixed_ready(g * 4, l.row()) ||
          !ensure_ion_kv_zeroed_upto(length + 1, length))
        return false;
    }
    for (int s = 0; s < kNumStages; ++s) {
      const size_t off = size_t(length) * kKvRowBytes;
      // Capture the device handles once. No slot swaps while the TPU is
      // consuming earlier graphs in this round.
      l.hk[s] = hk_buf[s];
      l.hv[s] = hv_buf[s];
      if (l.sparse()) {
        l.keys[s] = ion_qsa_keys[s];
        l.tail[s] = qsa_tail_mixed_buf[s];
        l.arch_k[s] = ion_hk_arch[s];
        l.arch_v[s] = ion_hv_arch[s];
      }
      l.k[s] = view_mem(l.sparse() ? ion_hk_arch[s] : hk_buf[s], off, kKvRowBytes);
      l.v[s] = view_mem(l.sparse() ? ion_hv_arch[s] : hv_buf[s], off, kKvRowBytes);
      l.mixed[s] = view_mem(l.sparse() ? qsa_tail_mixed_buf[s] : dev_mixed_hist[s],
                            size_t(l.sparse() ? l.row() : length) * kHidden * 2, kHidden * 2);
    }
    uint16_t mask[2304];
    const int used = l.sparse() ? kQsaBudget + (l.row() == 3 ? 0 : l.row() + 1) : l.pos + 1;
    std::fill_n(mask, used, 0);
    std::fill(mask + used, mask + l.win, f32_to_bf16(-10000.f));
    std::memcpy(cb.m[i], mask, l.win * 2);
    return true;
  }

  bool batch_score(int s, int i, const DecodeLane& l) {
    const auto* g = qsa_group_net[s];
    const bool q1 = l.row() != 3 && qsa_group_q1_stage >= 0;
    if (q1 && qsa_query_net[s]) {
      return query_score(s, qsa_score_configs[l.score_stage].second, l.mixed[s], cb.tc[i], cb.ts[i],
                         l.keys[s], cb.score[i]);
    }
    const auto& st = g->stages[q1 ? qsa_group_q1_stage : 0];
    bm_tensor_t in[3] = {make_t(q1 ? l.mixed[s] : l.tail[s], g->input_dtypes[0], st.input_shapes[0]),
                         make_t(cb.tc[i], g->input_dtypes[1], st.input_shapes[1]),
                         make_t(cb.ts[i], g->input_dtypes[2], st.input_shapes[2])};
    auto key = l.row() == 3 ? view_mem(l.keys[s], size_t(l.pos / 4) * 256, 256) : qsa_comp_out_dev;
    bm_tensor_t out[2] = {make_t(qsa_queries_dev, g->output_dtypes[0], st.output_shapes[0]),
                          make_t(key, g->output_dtypes[1], st.output_shapes[1])};
    if (!launch(g, in, out)) return false;
    const auto* n = qsa_score_net;
    const auto& ss = n->stages[l.score_stage];
    const auto q = view_mem(qsa_queries_dev, q1 ? 0 : l.row() * 1024, 1024);
    bm_tensor_t ins[2] = {make_t(q, n->input_dtypes[0], ss.input_shapes[0]),
                          make_t(l.keys[s], n->input_dtypes[1], ss.input_shapes[1])};
    bm_tensor_t result = make_t(cb.score[i], n->output_dtypes[0], ss.output_shapes[0]);
    return launch(n, ins, &result);
  }

  static int window_index(int w) {
    return w == 64 ? 0 : w == 128 ? 1 : w == 512 ? 2 : 3;
  }

  bool batch_select(int i, const DecodeLane& l) {
    const size_t bytes = align_64(l.complete() * (qsa_score_output_is_bf16 ? 2u : 4u));
    if (bm_mem_invalidate_partial_device_mem(dev, &cb.score[i], 0, bytes) != BM_SUCCESS) return false;
    int32_t idx[kQsaTopGroups + 1];
    if (qsa_score_output_is_bf16)
      fast_top_k_sorted_bf16(static_cast<const uint16_t*>(cb.sc[i]), l.complete(), kQsaTopGroups, idx);
    else
      fast_top_k_sorted(static_cast<const float*>(cb.sc[i]), l.complete(), kQsaTopGroups, idx);
    const bool included = l.row() == 3 && idx[kQsaTopGroups - 1] == l.pos / 4;
    idx[kQsaTopGroups] = included ? 0 : l.pos / 4;
    if (l.row() == 3)
      static_cast<uint16_t*>(cb.m[i])[kQsaBudget + 3] = included ? f32_to_bf16(-10000.f) : 0;
    std::memcpy(cb.ix[i], idx, sizeof(idx));
    cpu_dsb_sy();
    return true;
  }

  // Each lane has two KV heads. Pair only matching physical windows or
  // archive capacities. Masks, group selections and outputs stay private.
  bool can_pair(const DecodeLane& a, const DecodeLane& b) const {
    if (!a.sparse()) return cb.pair_fa && !b.sparse() && a.win == b.win;
    return cb.pair_sparse && b.sparse() && a.gather_stage == b.gather_stage;
  }

  bool pair_attention(int s, int first, int second, const DecodeLane* lanes) {
    const auto& l = lanes[first];
    const bool sparse = l.sparse();
    const auto* net = sparse ? cb.pair_sparse : cb.pair_fa;
    int stage = window_index(l.win);
    size_t bytes = 0;
    if (sparse) {
      const int g = qsa_kv_gather_configs[l.gather_stage].first;
      bytes = size_t(g) * kQsaGroup * kKvRowBytes;
      stage = 0;
      while (stage < net->stage_num && net->stages[stage].input_shapes[1].dims[0] != g) ++stage;
      if (stage == net->stage_num) return false;
    }
    const auto& st = net->stages[stage];
    const int stride = sparse ? 5 : 4;
    bm_tensor_t inputs[10], outputs[2];
    for (int j = 0; j < 2; ++j) {
      const int i = j ? second : first;
      const auto* x = st.input_shapes + stride * j;
      auto* t = inputs + stride * j;
      t[0] = make_t(view_mem(cb.qg[s & 1], i * 16384, 8192), BM_BFLOAT16, x[0]);
      t[3] = make_t(cb.mask[i], BM_BFLOAT16, x[3]);
      if (sparse) {
        if (!batch_select(i, lanes[i])) return false;
        t[1] = make_t(view_mem(lanes[i].arch_k[s], 0, bytes), BM_BFLOAT16, x[1]);
        t[2] = make_t(view_mem(lanes[i].arch_v[s], 0, bytes), BM_BFLOAT16, x[2]);
        t[4] = make_t(view_mem(cb.index[i], 0, (kQsaTopGroups + 1) * sizeof(int32_t)), BM_INT32, x[4]);
      } else {
        t[1] = make_t(lanes[i].hk[s], BM_BFLOAT16, x[1]);
        t[2] = make_t(lanes[i].hv[s], BM_BFLOAT16, x[2]);
      }
      outputs[j] = make_t(view_mem(cb.attn, i * 8192, 8192), BM_BFLOAT16, st.output_shapes[j]);
    }
    return launch(net, inputs, outputs);
  }

  bool batch_attention(int s, int i, const DecodeLane& l) {
    const bool fused = l.sparse() && qsa_fa_net;
    if (l.sparse() && !batch_select(i, l)) return false;
    if (l.sparse() && !fused) {
      const auto* gather = qsa_kv_gather_net;
      const auto& gs = gather->stages[l.gather_stage];
      bm_tensor_t src[3] = {make_t(l.arch_k[s], gather->input_dtypes[0], gs.input_shapes[0]),
                            make_t(l.arch_v[s], gather->input_dtypes[1], gs.input_shapes[1]),
                            make_t(cb.index[i], gather->input_dtypes[2], gs.input_shapes[2])};
      bm_tensor_t dst[2] = {make_t(l.hk[s], gather->output_dtypes[0], gs.output_shapes[0]),
                            make_t(l.hv[s], gather->output_dtypes[1], gs.output_shapes[1])};
      if (!launch(gather, src, dst)) return false;
    }
    const auto* n = cb.fa[window_index(l.win)];
    const auto& st = n->stages[0];
    bm_tensor_t in[5] = {
        make_t(view_mem(cb.qg[s & 1], i * 16384, 8192), n->input_dtypes[0], st.input_shapes[0]),
        make_t(l.hk[s], n->input_dtypes[1], st.input_shapes[1]),
        make_t(l.hv[s], n->input_dtypes[2], st.input_shapes[2]),
        make_t(cb.mask[i], n->input_dtypes[3], st.input_shapes[3])};
    bm_tensor_t out = make_t(view_mem(cb.attn, i * 8192, 8192), n->output_dtypes[0], st.output_shapes[0]);
    if (fused) {
      const int groups = qsa_kv_gather_configs[l.gather_stage].first;
      return launch_window(qsa_fa_net, groups, l.arch_k[s], l.arch_v[s], cb.index[i], 1, in, &out);
    }
    return launch(n, in, &out);
  }

  bool batch_shift(int s, int count, int b, const DecodeLane* lanes) {
    const auto* net = cb.graph[b][s];
    const auto& st = net->stages[0];
    bm_tensor_t in[10], out[17];
    int ni = 0, no = 0;
    auto input = [&](bm_device_mem_t m) {
      in[ni] = make_t(m, net->input_dtypes[ni], st.input_shapes[ni]);
      ++ni;
    };
    auto output = [&](bm_device_mem_t m) {
      out[no] = make_t(m, net->output_dtypes[no], st.output_shapes[no]);
      ++no;
    };
    input(cb.res[s & 1]);
    if (s) {
      input(cb.qg[(s - 1) & 1]);
      input(cb.inj[(s - 1) & 1]);
      input(cb.attn);
    }
    output(cb.res[(s + 1) & 1]);
    if (s < kNumStages) {
      input(cb.conv[cb.bank][s]);
      for (int j = 0; j < 3; ++j) input(cb.rec[3 * s + j]);
      input(cb.cos);
      input(cb.sin);
      if (!s) {
        input(cb.ple);
        input(cb.hist[cb.bank]);
      }
      output(cb.conv[1 - cb.bank][s]);
      output(cb.qg[s & 1]);
      if (b > 4) {
        // One IO tag per destination row would overflow the tag space.
        // K[B,512], V[B,512] and mixed[B,2048] are contiguous in this
        // arena. Scatter only these rows, before the dependent score/FA.
        output(view_mem(cb.packed_rows, 0, b * 1024));
        output(view_mem(cb.packed_rows, b * 1024, b * 1024));
        output(cb.inj[s & 1]);
        if (!s) output(cb.hist[1 - cb.bank]);
        output(view_mem(cb.packed_rows, b * 2048, b * 4096));
        if (ni != net->input_num || no != net->output_num || !launch(net, in, out))
          return false;
        const auto* sc = cb.scatter[b];
        const auto& shape = sc->stages[0];
        auto src = make_t(cb.packed_rows, BM_BFLOAT16, shape.input_shapes[0]);
        bm_tensor_t rows[3 * kMaxBatch];
        for (int i = 0; i < b; ++i) {
          rows[i] = make_t(lanes[i].k[s], BM_BFLOAT16, shape.output_shapes[i]);
          rows[b+i] = make_t(lanes[i].v[s], BM_BFLOAT16, shape.output_shapes[b+i]);
          rows[2*b+i] = make_t(lanes[i].mixed[s], BM_BFLOAT16, shape.output_shapes[2*b+i]);
        }
        return launch(sc, &src, rows);
      }
      for (int i = 0; i < b; ++i) output(i < count ? lanes[i].k[s] : view_mem(cb.dummy, 0, 1024));
      for (int i = 0; i < b; ++i) output(i < count ? lanes[i].v[s] : view_mem(cb.dummy, 1024, 1024));
      output(cb.inj[s & 1]);
      if (!s) output(cb.hist[1 - cb.bank]);
      for (int i = 0; i < b; ++i) output(i < count ? lanes[i].mixed[s] : view_mem(cb.dummy, 2048, 4096));
    }
    return ni == net->input_num && no == net->output_num && launch(net, in, out);
  }

  bool batch_lm(int count, int b, int* tokens) {
    const auto* n = cb.graph[b][11];
    const auto& st = n->stages[0];
    bm_tensor_t in = make_t(cb.res[1], n->input_dtypes[0], st.input_shapes[0]);
    bm_tensor_t out[cv84x6::kMaxCores + 2];
    for (int j = 0; j < n->output_num; ++j) {
      auto mem = j < shards ? cb.logits[j] : j == shards ? cb.values : cb.indices;
      out[j] = make_t(mem, n->output_dtypes[j], st.output_shapes[j]);
    }
    float vals[cv84x6::kMaxCores * kMaxBatch];
    int32_t ids[cv84x6::kMaxCores * kMaxBatch];
    if (!launch(n, &in, out) || !sync_dev() ||
        !read_cached(cb.values, cb.val, vals, winner_bytes(b)) ||
        !read_cached(cb.indices, cb.idx, ids, winner_bytes(b)))
      return false;
    for (int i = 0; i < count; ++i) tokens[i] = winner(vals, ids, i);
    return true;
  }

  bool step_batch(int count, const int* ids, const int32_t* tok, int* result) {
    if (!cb.enabled || failed || count < 2 || count > cb.limit || !ids || !tok || !result) return false;
    const int b = count == 3 && !cb.graph[3][0] ? 4 : count;
    const double start = now_us();
    const bool change = cb.count != count || !std::equal(ids, ids + count, cb.ids);
    for (int i = 0; i < count; ++i) {
      if (std::find(ids, ids + i, ids[i]) != ids + i || tok[i] < 0 || tok[i] >= kVocab ||
          !select_session(ids[i]) || length <= 0 || length >= capacity || position < 0 ||
          position >= capacity)
        return false;
    }
    if (change && !flush_batch(cb.graph[3][0] ? count : 0, ids)) return false;
    FgBusyGuard guard(this);
    DecodeLane lanes[kMaxBatch]{};
    int sparse = 0;
    for (int i = 0; i < count; ++i) {
      auto& l = lanes[i];
      if (!select_session(ids[i])) return false;
      if (!prepare_lane(i, l)) {
        // No token has advanced yet. A slot without a device archive can
        // use the established single-session host KV fallback.
        if (hw_fault || !flush_batch()) return false;
        for (int j = 0; j < count; ++j)
          if (!select_session(ids[j]) || !append(tok + j, 1, nullptr, nullptr, 0, result + j, nullptr))
            return false;
        return true;
      }
      if ((i >= cb.count || cb.ids[i] < 0) && !transfer_batch_state(i, true)) return false;
      sparse += l.sparse();
    }
    if (change && !sync_dev()) return false;
    if (change && b != count) {
      // A padded slot must never inherit NaNs or a cancelled request's state.
      std::vector<uint8_t> z(cb_rec, 0);
      auto clear = [&](bm_device_mem_t mem, size_t n) {
        return bm_memcpy_s2d_partial(dev, view_mem(mem, count * n, n), z.data(), n) == BM_SUCCESS;
      };
      for (auto& x : cb.rec)
        if (!clear(x, cb_rec)) return false;
      for (auto& x : cb.conv[cb.bank])
        if (!clear(x, cb_conv)) return false;
      if (!clear(cb.hist[cb.bank], cb_hist) || !clear(cb.attn, 8192)) return false;
    }
    cb.count = count;
    std::copy(ids, ids + count, cb.ids);
    const double t0 = now_us();
    uint16_t emb[kMaxBatch][kResDim]{}, ple[kMaxBatch][kHidden]{}, cos[kMaxBatch][kRopeDim]{}, sin[kMaxBatch][kRopeDim]{};
    if (ple_mem_mode == PleMemMode::EmmcDirect) {
      for (int i = 0; i < count; ++i)
        if (!lookup_ple_token(tok[i], lanes[i].prev, lanes[i].older, ple[i], false)) return false;
    } else {
      uint32_t rows[kMaxBatch][kPleMaxHeads];
      for (int i = 0; i < count; ++i)
        ple_hash_window(ple_hdr, tok[i], lanes[i].prev, lanes[i].older, rows[i]);
      const int nh = ple_hdr.num_heads;
      pool4.run([&](int tid, int nt) {
        for (int r = tid; r < count * nh; r += nt) {
          const int h = r % nh, i = r / nh;
          ple_unpack_row_bf16(ple_hdr, ple_head_ptrs[h] + size_t(rows[i][h]) * ple_hdr.row_stride,
                              ple[i] + h * cv84x6::q4cpu::kPleHeadDim);
        }
      });
      ple_stats.lookups += nh * count;
      ple_stats.hits += nh * count;
      ple_stats.bigram_lookups += nh * count / 2;
      ple_stats.bigram_hits += nh * count / 2;
      ple_stats.trigram_lookups += nh * count / 2;
      ple_stats.trigram_hits += nh * count / 2;
    }
    const double t1 = now_us();
    ple_stats.last_decode_ple_us = t1 - t0;
    ple_stats.decode_steps += count;
    for (int i = 0; i < count; ++i) {
      if (!select_session(ids[i])) return false;
      auto& l = lanes[i];
      uint16_t h[kHidden];
      embed.lookup_bf16(tok[i], h);
      tile4_row_bf16(emb[i], h);
      float c[kRopeDim], sn[kRopeDim];
      position = mrope.step(position, -1, c, sn, cos[i], sin[i]);
      cos_hist.insert(cos_hist.end(), c, c + kRopeDim);
      sin_hist.insert(sin_hist.end(), sn, sn + kRopeDim);
      if (tok[i] != eos_id)
        session_trans.record(l.older == eos_id ? -1 : l.older, l.prev == eos_id ? -1 : l.prev, tok[i]);
      ple_prev[0] = tok[i] == eos_id ? eos_id : l.prev;
      ple_prev[1] = tok[i];
      if (l.sparse()) {
        ion_kv_dirty_rows = std::max(ion_kv_dirty_rows, length + 1);
        const bool q1 = l.row() != 3 && qsa_group_q1_stage >= 0;
        const int base = l.pos - (q1 ? 0 : l.row()) - hist_base;
        if (base < 0 || size_t(l.pos - hist_base + 1) * kRopeDim > cos_hist.size()) return false;
        auto fill = [&](void* dst, const std::vector<float>& src) {
          const int n = (q1 ? 1 : l.row() + 1) * kRopeDim;
          std::memset(dst, 0, 4 * kRopeDim * 4);
          const float* ptr = src.data() + size_t(base) * kRopeDim;
          if (qsa_group_cs_is_bf16) {
            for (int j = 0; j < n; ++j) static_cast<uint16_t*>(dst)[j] = f32_to_bf16(ptr[j]);
          } else
            std::memcpy(dst, ptr, n * 4);
        };
        fill(cb.c[i], cos_hist);
        fill(cb.s[i], sin_hist);
      }
    }
    cpu_dsb_sy();
    if (bm_memcpy_s2d_partial(dev, cb.res[0], emb, b * sizeof(emb[0])) != BM_SUCCESS ||
        bm_memcpy_s2d_partial(dev, cb.ple, ple, b * sizeof(ple[0])) != BM_SUCCESS ||
        bm_memcpy_s2d_partial(dev, cb.cos, cos, b * sizeof(cos[0])) != BM_SUCCESS ||
        bm_memcpy_s2d_partial(dev, cb.sin, sin, b * sizeof(sin[0])) != BM_SUCCESS)
      return false;
    double trunk = 0, attention = 0, submit = 0;
    const double t2 = now_us();
    if (!batch_shift(0, count, b, lanes)) return false;
    // Each attention lane has its own I/O views. Pair equal windows
    // across intervening lanes without permuting the packed states or
    // outputs. A positive entry names a partner; -1 is its second lane.
    int partner[kMaxBatch]{};
    for (int i = 0; i < count; ++i) {
      if (partner[i] < 0) continue;
      for (int j = i + 1; j < count; ++j) {
        if (partner[j] || !can_pair(lanes[i], lanes[j])) continue;
        partner[i] = j;
        partner[j] = -1;
        break;
      }
    }
    // The hardware FIFO holds 16 launches. A sparse lane contributes a
    // group/score pair before the fence and a gather/FA pair afterwards.
    // Include the scatter in the budget, including at the first stage.
    const int shift_cost = b > 4 ? 2 : 1;
    int queued = shift_cost;
    auto reserve = [&](int n) {
      if (queued + n > 16) {
        if (!sync_dev()) return false;
        queued = 0;
      }
      queued += n;
      return true;
    };
    for (int s = 0; s < kNumStages; ++s) {
      if (profile && !sync_dev()) return false;
      const double ta = profile ? now_us() : 0;
      if (sparse) {
        for (int i = 0; i < count; ++i)
          if (lanes[i].sparse() && (!reserve(2) || !batch_score(s, i, lanes[i]))) return false;
        if (!sync_dev()) return false;
        queued = 0;
      }
      for (int i = 0; i < count; ++i) {
        if (partner[i] < 0) continue;
        if (partner[i]) {
          if (!reserve(1) || !pair_attention(s, i, partner[i], lanes)) return false;
        } else {
          const int cost = 1 + int(lanes[i].sparse() && !qsa_fa_net);
          if (!reserve(cost) || !batch_attention(s, i, lanes[i])) return false;
        }
      }
      if (profile && !sync_dev()) return false;
      const double ts = profile ? now_us() : 0;
      if (!reserve(s + 1 == kNumStages ? 1 : shift_cost) ||
          !batch_shift(s + 1, count, b, lanes)) return false;
      if (profile) {
        submit += now_us() - ts;
        attention += ts - ta;
      }
      // Keep the original burst boundaries on legacy graphs.
      if (b <= 4 && (sparse ? sparse == 4 : s % 3 == 2)) {
        if (!sync_dev()) return false;
        queued = 0;
      }
    }
    if (profile && !sync_dev()) return false;
    const double tl = now_us();
    if (!reserve(1) || !batch_lm(count, b, result)) return false;
    cb.bank = 1 - cb.bank;
    for (int i = 0; i < count; ++i) {
      if (!select_session(ids[i])) return false;
      const auto& l = lanes[i];
      if (l.sparse()) {
        ion_kv_archived_len = length + 1;
        if (l.row() == 3) {
          qsa_groups_done = (length + 1) / 4;
          ion_qsa_keys_synced = qsa_groups_done;
          hist_base = host_hist_synced = length + 1;
          cos_hist.clear();
          sin_hist.clear();
          for (auto& x : mixed_hist) x.clear();
          qsa_tail_valid_start = -1;
          qsa_tail_valid_rows = 0;
        } else {
          qsa_tail_valid_start = length - l.row();
          qsa_tail_valid_rows = l.row() + 1;
        }
      }
      ++length;
      invalidate_qsa_slot_cache();
    }
    if (profile) {
      trunk = tl - t2 - attention;
      std::fprintf(stderr,
                   "[q4f-cb] active=%d b=%d sparse=%d state_us=%.1f ple_us=%.1f front_us=%.1f trunk_us=%.1f "
                   "attention_us=%.1f stage_submit_us=%.1f lm_us=%.1f total_us=%.1f\n",
                   count, b, int(sparse), t0 - start, t1 - t0, t2 - t1, trunk, attention, submit,
                   now_us() - tl, now_us() - start);
    }
    return true;
  }

  bool append(const int32_t* token_ids, int count,
              const int32_t* patches, const float* image_embeds, int num_image_embeds,
              int* out_next, float* out_logits) {
    if (failed || !token_ids || !out_next || count < 1 || count > capacity - length) return false;
    int needed_rows = 0;
    for (int i = 0; i < count; ++i) {
      if (token_ids[i] < 0 || token_ids[i] >= kVocab) return false;
      if (patches && patches[i] >= 0 && (!image_embeds || ++needed_rows > num_image_embeds)) return false;
    }
    // Latch engine-wide `failed` ONLY on true TPU/bmlib hardware faults (launch/sync failure),
    // never on per-request software/validation errors — keeps other O10 slots and reset() alive.
    auto handle_append_fail = [&]() -> bool {
      if (hw_fault) {
        failed = true;
      } else if (plan_.sync(dev) != BM_SUCCESS) {
        hw_fault = true;
        failed = true;
      }
      return false;
    };
    if (count == 1 && (!patches || patches[0] < 0) && length < kQsaExactThreshold) {
      if (!decode_one_fast(token_ids[0], out_next, out_logits)) return handle_append_fail();
      return true;
    }
    invalidate_dec_mask_cache();

    int img_cursor = 0;
    // When entering QSA batched prefill from causal region (or continuing right at pos == 2048),
    // split at kQsaBudget (2048, exact 512 groups) instead of 2051+1=2052: at pos=2048 all 512 groups
    // are selected (100% exact causal for 2048..2050 too) and 2K+2K / 4K / 8K / 16K align cleanly to
    // 2048-token chunks with zero seq=1 / step_one_qsa boundary penalty!
    const bool split_at_qsa_budget = (use_batched_prefill && has_batched_qsa &&
                                      use_cpu_ple && use_cpu_embed && use_cpu_rope &&
                                      !pf_lens.empty() && length <= kQsaBudget &&
                                      length + count > kQsaExactThreshold &&
                                      (length + count - kQsaBudget) >= pf_lens.front());
    const int causal_limit = split_at_qsa_budget ? kQsaBudget : kQsaExactThreshold;
    int split_causal = std::min(count, std::max(0, causal_limit - length));

    // O5-2: Hoist cross-boundary causal -> QSA async PLE double-buffering to append().
    // When eMMC direct prefill spans pos=2048 (e.g. cold 4K = 2K causal + 2K QSA), precompute
    // Chunk 0 of the upcoming QSA phase and prefetch it into the alternate pf_ple_buf bank while
    // the last causal chunk runs on TPU — eliminating the ~139-800 ms cold 4K boundary stall!
    CrossPrefetchState cross_pf;
    if (split_causal > 0 && split_at_qsa_budget &&
        ple_mem_mode == PleMemMode::EmmcDirect && prefill_async_enabled) {
      int chunk_limit = pf_max_len;
      const char* ec_env = std::getenv("CV_Q4F_PF_EMMC_CHUNK");
      if (ec_env && ec_env[0]) {
        const int v = std::atoi(ec_env);
        if (v >= pf_lens.front()) chunk_limit = std::min(chunk_limit, v);
      }
      const auto causal_plan = plan_pf_chunks(split_causal, length, chunk_limit, /*is_qsa=*/false);
      int causal_sum = 0;
      for (const auto& c : causal_plan) causal_sum += c.valid_L;
      int tail_reserve = 0;
      const char* tr_env = std::getenv("CV_Q4F_QSA_EXACT_TAIL");
      if (tr_env && tr_env[0]) tail_reserve = std::max(0, std::atoi(tr_env));
      const int qsa_rem_n = count - split_causal;
      const int qsa_max_b = std::max(0, qsa_rem_n - tail_reserve);
      const auto qsa_plan0 = plan_pf_chunks(qsa_max_b, kQsaBudget, chunk_limit, /*is_qsa=*/true);
      if (causal_sum == split_causal && !qsa_plan0.empty()) {
        const int first_qsa_vL = qsa_plan0[0].valid_L;
        int32_t sim_p0 = ple_prev[0];
        int32_t sim_p1 = ple_prev[1];
        bool valid_ids = true;
        for (int i = 0; i < split_causal; ++i) {
          const int32_t t = token_ids[i];
          if (t < 0 || t >= kVocab) {
            valid_ids = false;
            break;
          }
          if (t == eos_id) {
            sim_p0 = eos_id;
            sim_p1 = eos_id;
          } else {
            sim_p0 = sim_p1;
            sim_p1 = t;
          }
        }
        if (valid_ids && first_qsa_vL > 0) {
          cross_pf.wins.resize(size_t(first_qsa_vL) * 3);
          for (int i = 0; i < first_qsa_vL; ++i) {
            const int32_t t = token_ids[split_causal + i];
            if (t < 0 || t >= kVocab) {
              valid_ids = false;
              break;
            }
            cross_pf.wins[size_t(i) * 3 + 0] = t;
            cross_pf.wins[size_t(i) * 3 + 1] = sim_p1;
            cross_pf.wins[size_t(i) * 3 + 2] = sim_p0;
            if (t == eos_id) {
              sim_p0 = eos_id;
              sim_p1 = eos_id;
            } else {
              sim_p0 = sim_p1;
              sim_p1 = t;
            }
          }
          if (valid_ids) {
            cross_pf.target_vL = first_qsa_vL;
          } else {
            cross_pf.wins.clear();
          }
        }
      }
    }

    if (split_causal > 0) {
      bool want_logits = (split_causal == count);
      int batched_done = 0;
      if (use_batched_prefill && use_cpu_ple && use_cpu_embed && use_cpu_rope &&
          !pf_lens.empty() && split_causal >= pf_lens.front()) {
        if (!prefill_chunk_batched_causal(token_ids, split_causal, patches, image_embeds, num_image_embeds,
                                          &img_cursor, want_logits, out_next, out_logits, &batched_done,
                                          cross_pf.target_vL > 0 ? &cross_pf : nullptr)) {
          return handle_append_fail();
        }
      }
      const int rem_causal = split_causal - batched_done;
      if (rem_causal > 0) {
        if (cross_pf.active && cross_pf.th.joinable()) {
          cross_pf.th.join();
          cross_pf.active = false;
        }
        if (!prefill_chunk_causal(token_ids + batched_done, rem_causal,
                                  patches ? (patches + batched_done) : nullptr,
                                  image_embeds, num_image_embeds, &img_cursor,
                                  want_logits, out_next, out_logits)) {
          return handle_append_fail();
        }
      }
    }
    int qsa_off = split_causal;
    int qsa_n = count - split_causal;
    if (qsa_n > 0 && use_batched_prefill && has_batched_qsa &&
        use_cpu_ple && use_cpu_embed && use_cpu_rope &&
        !pf_lens.empty() && qsa_n >= pf_lens.front()) {
      // Align length to multiple of kQsaGroup (4) via exact step_one_qsa (at most 3 tokens)
      const int align_n = std::min(qsa_n, (kQsaGroup - (length % kQsaGroup)) % kQsaGroup);
      if (align_n > 0 && cross_pf.active && cross_pf.th.joinable()) {
        cross_pf.th.join();
        cross_pf.active = false;
      }
      for (int i = 0; i < align_n; ++i) {
        const int idx = qsa_off + i;
        const int patch = patches ? patches[idx] : -1;
        const float* img_row = nullptr;
        if (patch >= 0) {
          if (!image_embeds || img_cursor >= num_image_embeds) {
            return false;
          }
          img_row = image_embeds + size_t(img_cursor++) * kHidden;
        }
        const bool last_tok = (idx + 1 == count);
        if (!step_one_qsa(token_ids[idx], patch, img_row, last_tok, out_next, out_logits)) {
          return handle_append_fail();
        }
      }
      qsa_off += align_n;
      qsa_n -= align_n;
      if (qsa_n >= pf_lens.front()) {
        int bqsa_done = 0;
        if (!prefill_chunk_batched_qsa(token_ids + qsa_off, qsa_n,
                                       patches ? (patches + qsa_off) : nullptr,
                                       image_embeds, num_image_embeds, &img_cursor,
                                       /*compute_logits=*/true, out_next, out_logits, &bqsa_done,
                                       cross_pf.active ? &cross_pf : nullptr)) {
          return handle_append_fail();
        }
        qsa_off += bqsa_done;
        qsa_n -= bqsa_done;
      }
    }
    // Defensive guard: if batched QSA consumed 0 tokens while length < 2051 (e.g., CV_Q4F_QSA_EXACT_TAIL
    // reserved all remaining tokens at pos==2048), finish [length..2051) causally before step_one_qsa.
    if (qsa_n > 0 && length < kQsaExactThreshold) {
      const int fix_causal = std::min(qsa_n, kQsaExactThreshold - length);
      const bool want_logits = (fix_causal == qsa_n);
      if (!prefill_chunk_causal(token_ids + qsa_off, fix_causal,
                                patches ? (patches + qsa_off) : nullptr,
                                image_embeds, num_image_embeds, &img_cursor,
                                want_logits, out_next, out_logits)) {
        return handle_append_fail();
      }
      qsa_off += fix_causal;
      qsa_n -= fix_causal;
    }
    if (qsa_n > 0) {
      const bool qsa_async = (use_cpu_ple && use_cpu_embed && use_cpu_rope &&
                              ple_mem_mode == PleMemMode::EmmcDirect &&
                              prefill_async_enabled && qsa_n > 1);
      if (qsa_async) {
        wait_spec_idle();
        std::vector<int32_t> qsa_wins(size_t(qsa_n) * 3);
        int32_t sim_p0 = ple_prev[0];
        int32_t sim_p1 = ple_prev[1];
        for (int q = 0; q < qsa_n; ++q) {
          const int32_t t = token_ids[qsa_off + q];
          if (t < 0 || t >= kVocab) {
            return false;
          }
          qsa_wins[size_t(q) * 3 + 0] = t;
          qsa_wins[size_t(q) * 3 + 1] = sim_p1;
          qsa_wins[size_t(q) * 3 + 2] = sim_p0;
          if (t == eos_id) {
            sim_p0 = eos_id;
            sim_p1 = eos_id;
          } else {
            sim_p0 = sim_p1;
            sim_p1 = t;
          }
        }

        constexpr int kQsaRingSlots = 256;
        constexpr int kQsaBatch = 32;
        std::vector<uint16_t> qsa_ring(size_t(kQsaRingSlots) * kHidden);
        std::mutex ring_mu;
        std::condition_variable ring_cv;
        int ring_prod = 0;
        int ring_cons = 0;
        bool ring_abort = false;
        bool ring_ok = true;
        BatchPleDelta ring_delta{};

        std::thread qsa_bg_th([&]() {
          std::vector<uint16_t> tmp_batch(size_t(kQsaBatch) * kHidden);
          int produced = 0;
          while (produced < qsa_n) {
            int can_produce = 0;
            {
              std::unique_lock<std::mutex> lk(ring_mu);
              ring_cv.wait(lk, [&]() {
                return ring_abort || (ring_prod - ring_cons) < (kQsaRingSlots - kQsaBatch);
              });
              if (ring_abort) break;
              int free_slots = kQsaRingSlots - (ring_prod - ring_cons);
              can_produce = std::min({kQsaBatch, qsa_n - produced, free_slots});
            }
            if (can_produce <= 0) break;
            BatchPleDelta bd{};
            if (!fill_ple_batch_direct(qsa_wins.data() + size_t(produced) * 3, can_produce,
                                       tmp_batch.data(), bg_ple_io, &bd)) {
              std::lock_guard<std::mutex> lk(ring_mu);
              ring_ok = false;
              ring_abort = true;
              ring_cv.notify_all();
              return;
            }
            for (int j = 0; j < can_produce; ++j) {
              const size_t slot = static_cast<size_t>((produced + j) % kQsaRingSlots);
              std::memcpy(qsa_ring.data() + slot * kHidden,
                          tmp_batch.data() + size_t(j) * kHidden,
                          kHidden * 2);
            }
            ring_delta.lookups += bd.lookups;
            ring_delta.hits += bd.hits;
            ring_delta.misses += bd.misses;
            ring_delta.bigram_lookups += bd.bigram_lookups;
            ring_delta.bigram_hits += bd.bigram_hits;
            ring_delta.trigram_lookups += bd.trigram_lookups;
            ring_delta.trigram_hits += bd.trigram_hits;
            ring_delta.pread_calls += bd.pread_calls;
            ring_delta.pread_bytes += bd.pread_bytes;
            ring_delta.elapsed_us += bd.elapsed_us;
            produced += can_produce;
            {
              std::lock_guard<std::mutex> lk(ring_mu);
              ring_prod = produced;
            }
            ring_cv.notify_all();
          }
        });

        struct QsaRingJoinGuard {
          std::mutex* mu;
          std::condition_variable* cv;
          bool* abort_flag;
          std::thread* th;
          ~QsaRingJoinGuard() {
            {
              std::lock_guard<std::mutex> lk(*mu);
              *abort_flag = true;
            }
            cv->notify_all();
            if (th->joinable()) th->join();
          }
        } qsa_guard{&ring_mu, &ring_cv, &ring_abort, &qsa_bg_th};

        for (int q = 0; q < qsa_n; ++q) {
          {
            std::unique_lock<std::mutex> lk(ring_mu);
            ring_cv.wait(lk, [&]() { return ring_prod > q || !ring_ok || ring_abort; });
            if (!ring_ok || ring_prod <= q) {
              return handle_append_fail();
            }
          }
          const int i = qsa_off + q;
          int p = patches ? patches[i] : -1;
          const float* ie = (p >= 0 && image_embeds && img_cursor < num_image_embeds)
                                ? (image_embeds + size_t(img_cursor++) * kHidden)
                                : nullptr;
          bool want_logits = (i + 1 == count);
          const uint16_t* ple_slot = qsa_ring.data() + size_t(q % kQsaRingSlots) * kHidden;
          if (!step_one_qsa(token_ids[i], p, ie, want_logits, out_next, out_logits, ple_slot)) {
            return handle_append_fail();
          }
          {
            std::lock_guard<std::mutex> lk(ring_mu);
            ring_cons = q + 1;
          }
          ring_cv.notify_all();
        }

        if (qsa_bg_th.joinable()) qsa_bg_th.join();
        merge_batch_ple_delta(ring_delta, qsa_n);
      } else {
        for (int i = qsa_off; i < count; ++i) {
          int p = patches ? patches[i] : -1;
          const float* ie = (p >= 0 && image_embeds && img_cursor < num_image_embeds)
                                ? (image_embeds + size_t(img_cursor++) * kHidden)
                                : nullptr;
          bool want_logits = (i + 1 == count);
          if (!step_one_qsa(token_ids[i], p, ie, want_logits, out_next, out_logits, nullptr)) {
            return handle_append_fail();
          }
        }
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
      bool ok = plan_.launch_host(rt, net, ins, outs, out_shapes.data());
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

  int snap_target_precompress_groups() const {
    if (!snap_precompress_enabled || length < 1024 || length > kQsaExactThreshold) {
      return qsa_groups_done;
    }
    if (!has_batched_qsa || !use_cpu_rope || qsa_group_batch_len <= 0) {
      return qsa_groups_done;
    }
    const int batch_g = qsa_group_batch_len / kQsaGroup;
    const int target_g = (length / qsa_group_batch_len) * batch_g;
    if (target_g > qsa_max_groups) return qsa_groups_done;
    return std::max(qsa_groups_done, target_g);
  }

  size_t snapshot_bytes() const {
    const int eff_g = snap_target_precompress_groups();
    const int eff_hbase = (eff_g > qsa_groups_done) ? (eff_g * kQsaGroup) : hist_base;
    return snapshot_bytes_for(length, eff_hbase, eff_g);
  }

  bool save_snapshot(uint8_t* dst, size_t max_bytes, size_t* out_bytes) {
    if (failed) return false;
    if (ion_kv_active) {
      if (!sync_ion_kv_to_host()) return false;
    }
    const int target_g = snap_target_precompress_groups();
    const bool do_precompress = (target_g > qsa_groups_done);
    const int eff_hbase = do_precompress ? (target_g * kQsaGroup) : hist_base;
    const int eff_g = do_precompress ? target_g : qsa_groups_done;
    const size_t need = snapshot_bytes_for(length, eff_hbase, eff_g);
    if (out_bytes) *out_bytes = need;
    if (!dst || max_bytes < need) return false;
#if defined(MADV_NOHUGEPAGE)
    // Avoid synchronous Linux 5.10 THP compaction stalls (~150 ms) when host page cache holds ~26 GiB!
    if (need >= (2u << 20)) {
      const uintptr_t addr = reinterpret_cast<uintptr_t>(dst);
      const uintptr_t pg_start = addr & ~uintptr_t(4095);
      const uintptr_t pg_end = (addr + need + 4095u) & ~uintptr_t(4095);
      ::madvise(reinterpret_cast<void*>(pg_start), size_t(pg_end - pg_start), MADV_NOHUGEPAGE);
    }
#endif

    const size_t conv_b = size_t(kLinearPerStage) * kConvDim * kConvK * 2;
    const size_t rec_b = kRecElems * 2;
    const size_t ple_b = kResDim * kPleHistCols * 2;
    const size_t kv_b = size_t(length) * kKvRowBytes;
    const int eff_tail = length - eff_hbase;
    if (eff_tail < 0) return false;

    uint8_t* const p_hdr = dst;
    uint8_t* const p_conv = p_hdr + sizeof(SnapHeader);
    uint8_t* const p_rec = p_conv + size_t(kNumStages) * conv_b;
    uint8_t* const p_ple = p_rec + size_t(kNumLinear) * rec_b;
    uint8_t* const p_kv = p_ple + ple_b;
    uint8_t* const p_tail_mx = p_kv + size_t(kNumStages) * 2 * kv_b;
    uint8_t* const p_tail_cs = p_tail_mx + size_t(kNumStages) * size_t(eff_tail) * kHidden * 2;
    uint8_t* const p_qsa_k = p_tail_cs + size_t(eff_tail) * kRopeDim * 4 * 2;

    if (do_precompress) {
      // O4: Pre-compress 1024..2048 causal mixed_hist directly from Cached dev_mixed_hist into
      // QSA compressed keys using ping-pong pf_qsa_*_buf[2], overlapping Cached rec_buf + hk/hv
      // snapshot copies with TPU qsa_group execution (2K snapshot: 160 MB / 101 ms -> ~78 MB / <40 ms!).
      const int orig_synced = host_hist_synced;
      const int orig_hbase = hist_base;
      const int N = qsa_group_batch_len;
      const int batch_g = N / kQsaGroup;
      const int new_base = target_g * kQsaGroup;
      if (length > max_stage_win || size_t(length - orig_hbase) * kRopeDim > cos_hist.size()) {
        return false;
      }

      // 1) Pipeline device invalidation (bg_inv) into a SINGLE sequential copy thread (bg_copy)
      //    so fresh anonymous mmap buffers suffer ZERO Linux kernel mmap_lock contention, while
      //    idle pf_exp_x_buf[0/1] + pf_exp_y_buf[0/1] batch all 8 blocks per stage into TPU FIFO
      //    (reducing 80 bm_thread_sync bubbles -> 10 syncs, zero extra ION!).
      if (length > 0 && host_kv_len != length && length > max_stage_win) return false;
      for (int s = 0; s < kNumStages; ++s) ensure_qsa_compressed_rows(s, size_t(target_g));

      const size_t mix_off_b = size_t(orig_synced) * kHidden * 2;
      const size_t mix_inv_b = (orig_synced < length) ? (size_t(length - orig_synced) * kHidden * 2) : 0;
      bool mix_inv_done[kNumStages]{};

      const int n_copy_items = kNumLinear + (length > 0 ? (kNumStages * 2) : 0);
      std::atomic<int> inv_ready{0};
      std::atomic<bool> bg_ok{true};
      std::thread bg_inv([&]() {
        int done_c = 0;
        for (int i = 0; i < kNumLinear; ++i) {
          if (bm_mem_invalidate_partial_device_mem(dev, &rec_buf[i], 0,
                                                   static_cast<unsigned int>(rec_b)) != BM_SUCCESS) {
            bg_ok.store(false, std::memory_order_release);
            inv_ready.store(n_copy_items, std::memory_order_release);
            return;
          }
          inv_ready.store(++done_c, std::memory_order_release);
        }
        if (length > 0) {
          for (int s = 0; s < kNumStages; ++s) {
            if (host_kv_len != length) {
              if (bm_mem_invalidate_partial_device_mem(dev, &hk_buf[s], 0,
                                                       static_cast<unsigned int>(kv_b)) != BM_SUCCESS) {
                bg_ok.store(false, std::memory_order_release);
                inv_ready.store(n_copy_items, std::memory_order_release);
                return;
              }
            }
            inv_ready.store(++done_c, std::memory_order_release);
            if (host_kv_len != length) {
              if (bm_mem_invalidate_partial_device_mem(dev, &hv_buf[s], 0,
                                                       static_cast<unsigned int>(kv_b)) != BM_SUCCESS) {
                bg_ok.store(false, std::memory_order_release);
                inv_ready.store(n_copy_items, std::memory_order_release);
                return;
              }
            }
            inv_ready.store(++done_c, std::memory_order_release);
          }
        }
      });
      std::thread bg_copy([&]() {
        for (int ci = 0; ci < n_copy_items; ++ci) {
          while (inv_ready.load(std::memory_order_acquire) <= ci) {
            std::this_thread::yield();
          }
          if (!bg_ok.load(std::memory_order_acquire)) return;
          if (ci < kNumLinear) {
            std::memcpy(p_rec + size_t(ci) * rec_b, rec_vaddr[ci], rec_b);
          } else if (length > 0) {
            const int kvi = ci - kNumLinear;
            const int s = kvi / 2;
            const bool is_v = (kvi & 1) != 0;
            uint8_t* out_p = p_kv + size_t(kvi) * kv_b;
            if (host_kv_len == length) {
              if (!is_v) host_hk[s].copy_rows_to(0, out_p, size_t(length));
              else host_hv[s].copy_rows_to(0, out_p, size_t(length));
            } else {
              std::memcpy(out_p, is_v ? hv_vaddr[s] : hk_vaddr[s], kv_b);
            }
          }
        }
      });
      struct CopyJoinGuard {
        std::thread* a;
        std::thread* b;
        ~CopyJoinGuard() {
          if (a && a->joinable()) a->join();
          if (b && b->joinable()) b->join();
        }
      } copy_guard{&bg_inv, &bg_copy};

      const int n_blocks = (target_g - qsa_groups_done) / batch_g;
      const size_t stage_toks = size_t(n_blocks) * size_t(N);
      const size_t h_stage_bytes = stage_toks * kHidden * 4;
      const size_t cs_stage_bytes = stage_toks * kRopeDim * 4;
      const size_t stage_x_need = align_4k(h_stage_bytes) + align_4k(cs_stage_bytes) * 2;
      const size_t stage_y_need = size_t(n_blocks) * size_t(batch_g) * 128 * 4;
      const size_t exp_bank_bytes = size_t(exp_bank_rows) * kHidden * 2;
      const bool use_stage_fifo = (!qsa_group_is_bf16 && n_blocks > 1 && use_expert_mlp_moe &&
                                   pf_exp_x_vaddr[0] && pf_exp_x_vaddr[1] &&
                                   pf_exp_y_vaddr[0] && pf_exp_y_vaddr[1] &&
                                   stage_x_need <= exp_bank_bytes && stage_y_need <= exp_bank_bytes);
      const int prep_nt = (pool4.num_threads >= 6) ? (pool4.num_threads - 2) : 0;

      if (use_stage_fifo) {
        const size_t cos_off = align_4k(h_stage_bytes);
        const size_t sin_off = cos_off + align_4k(cs_stage_bytes);
        const uint64_t x_dev_base[2] = {bm_mem_get_device_addr(pf_exp_x_buf[0]),
                                        bm_mem_get_device_addr(pf_exp_x_buf[1])};
        const uint64_t y_dev_base[2] = {bm_mem_get_device_addr(pf_exp_y_buf[0]),
                                        bm_mem_get_device_addr(pf_exp_y_buf[1])};
        const int t_start = qsa_groups_done * kQsaGroup;
        const float* cb_all = cos_hist.data() + size_t(t_start - orig_hbase) * kRopeDim;
        const float* sb_all = sin_hist.data() + size_t(t_start - orig_hbase) * kRopeDim;
        // Stage cos/sin into bank 0 now; bank 1 cos/sin is copied while Stage 0 runs on TPU!
        std::memcpy(static_cast<uint8_t*>(pf_exp_x_vaddr[0]) + cos_off, cb_all, cs_stage_bytes);
        std::memcpy(static_cast<uint8_t*>(pf_exp_x_vaddr[0]) + sin_off, sb_all, cs_stage_bytes);
        bool bank1_cs_copied = false;
        auto zero_exp_bank_parallel = [&](int bk) {
          uint8_t* bp = static_cast<uint8_t*>(pf_exp_x_vaddr[bk]);
          if (stage_x_need >= (1u << 20) && pool4.started && pool4.num_threads >= 2) {
            pool4.run([&](int tid, int nt) {
              const size_t lo = ((stage_x_need * size_t(tid)) / size_t(nt)) & ~size_t(63);
              const size_t hi = (tid + 1 == nt)
                                    ? stage_x_need
                                    : (((stage_x_need * size_t(tid + 1)) / size_t(nt)) & ~size_t(63));
              if (hi > lo) std::memset(bp + lo, 0, hi - lo);
            });
          } else {
            std::memset(bp, 0, stage_x_need);
          }
          if (exp_x_cached) flush_cached(pf_exp_x_buf[bk], stage_x_need);
          else cpu_dsb_sy();
        };
        bool bank_dirty[2]{true, true};
        struct BankZeroGuard {
          bool* dirty;
          std::function<void(int)> zero_fn;
          ~BankZeroGuard() {
            for (int bk = 0; bk < 2; ++bk) {
              if (dirty[bk]) {
                zero_fn(bk);
                dirty[bk] = false;
              }
            }
          }
        } bank_zero_guard{bank_dirty, zero_exp_bank_parallel};

        bool mix_s0_head_inv = false;
        auto prep_stage_blocks = [&](int s, int bk, int b_lo, int b_hi) -> bool {
          if (mix_inv_b > 0 && !mix_inv_done[s]) {
            if (s == 0 && b_lo == 0 && b_hi == 1 && n_blocks > 1 && orig_synced == 0) {
              const size_t head_b = size_t(N) * kHidden * 2;
              if (bm_mem_invalidate_partial_device_mem(dev, &dev_mixed_hist[0], 0,
                                                       static_cast<unsigned int>(head_b)) != BM_SUCCESS) {
                return false;
              }
              mix_s0_head_inv = true;
            } else if (s == 0 && mix_s0_head_inv) {
              const size_t head_b = size_t(N) * kHidden * 2;
              if (mix_inv_b > head_b &&
                  bm_mem_invalidate_partial_device_mem(dev, &dev_mixed_hist[0],
                                                       static_cast<unsigned int>(head_b),
                                                       static_cast<unsigned int>(mix_inv_b - head_b)) != BM_SUCCESS) {
                return false;
              }
              mix_inv_done[0] = true;
            } else {
              if (bm_mem_invalidate_partial_device_mem(dev, &dev_mixed_hist[s],
                                                       static_cast<unsigned int>(mix_off_b),
                                                       static_cast<unsigned int>(mix_inv_b)) != BM_SUCCESS) {
                return false;
              }
              mix_inv_done[s] = true;
            }
          }
          if (bk == 1 && !bank1_cs_copied) {
            std::memcpy(static_cast<uint8_t*>(pf_exp_x_vaddr[1]) + cos_off, cb_all, cs_stage_bytes);
            std::memcpy(static_cast<uint8_t*>(pf_exp_x_vaddr[1]) + sin_off, sb_all, cs_stage_bytes);
            bank1_cs_copied = true;
          }
          float* hp = static_cast<float*>(pf_exp_x_vaddr[bk]);
          const size_t row_begin = size_t(b_lo) * size_t(N);
          const size_t row_end = size_t(b_hi) * size_t(N);
          const size_t n_rows = row_end - row_begin;
          auto cvt_rows = [&](size_t r_lo, size_t r_hi) {
            for (size_t r = r_lo; r < r_hi; ++r) {
              const int abs_t = t_start + int(r);
              const uint16_t* src = (abs_t >= orig_synced)
                                        ? (static_cast<const uint16_t*>(dev_mixed_hist_vaddr[s]) + size_t(abs_t) * kHidden)
                                        : (mixed_hist[s].data() + size_t(abs_t - orig_hbase) * kHidden);
              float* dst_f = hp + r * kHidden;
#if defined(__aarch64__)
              for (int i = 0; i < kHidden; i += 8) {
                uint16x8_t b8 = vld1q_u16(src + i);
                vst1q_f32(dst_f + i, vreinterpretq_f32_u32(vshll_n_u16(vget_low_u16(b8), 16)));
                vst1q_f32(dst_f + i + 4, vreinterpretq_f32_u32(vshll_n_u16(vget_high_u16(b8), 16)));
              }
#else
              for (int i = 0; i < kHidden; ++i) dst_f[i] = bf16_to_f32(src[i]);
#endif
            }
          };
          if (n_rows >= 64 && pool4.started && pool4.num_threads > 1) {
            const int nt_u = (prep_nt > 0) ? std::min(prep_nt, pool4.num_threads) : pool4.num_threads;
            pool4.run_n(nt_u, [&](int tid, int nt) {
              cvt_rows(row_begin + (n_rows * size_t(tid)) / size_t(nt),
                       row_begin + (n_rows * size_t(tid + 1)) / size_t(nt));
            });
          } else {
            cvt_rows(row_begin, row_end);
          }
          if (exp_x_cached) {
            return flush_cached(pf_exp_x_buf[bk], stage_x_need);
          }
          cpu_dsb_sy();
          return true;
        };

        auto launch_stage_block_range = [&](int s, int bk, int b_lo, int b_hi) -> bool {
          const auto* net = qsa_group_net[s];
          const auto& st = net->stages[1];
          const size_t blk_hb = size_t(N) * kHidden * 4;
          const size_t blk_csb = size_t(N) * kRopeDim * 4;
          const size_t blk_kb = size_t(batch_g) * 128 * 4;
          for (int b = b_lo; b < b_hi; ++b) {
            bm_tensor_t ins[3] = {
                make_t(bm_mem_from_device(x_dev_base[bk] + size_t(b) * blk_hb, blk_hb),
                       net->input_dtypes[0], st.input_shapes[0]),
                make_t(bm_mem_from_device(x_dev_base[bk] + cos_off + size_t(b) * blk_csb, blk_csb),
                       net->input_dtypes[1], st.input_shapes[1]),
                make_t(bm_mem_from_device(x_dev_base[bk] + sin_off + size_t(b) * blk_csb, blk_csb),
                       net->input_dtypes[2], st.input_shapes[2]),
            };
            bm_tensor_t outs[2] = {
                make_t(pf_qsa_q_buf, net->output_dtypes[0], st.output_shapes[0]),
                make_t(bm_mem_from_device(y_dev_base[bk] + size_t(b) * blk_kb, blk_kb),
                       net->output_dtypes[1], st.output_shapes[1]),
            };
            if (!launch(net, ins, outs)) return false;
          }
          return true;
        };

        // Fast-start Stage 0: prep ONLY block 0 (2 MiB, ~0.3 ms) and launch immediately on TPU,
        // then overlap blocks 1..n_blocks-1 prep with block 0 execution!
        if (!prep_stage_blocks(0, 0, 0, 1)) return false;
        if (!launch_stage_block_range(0, 0, 0, 1)) return false;
        if (n_blocks > 1) {
          if (!prep_stage_blocks(0, 0, 1, n_blocks)) {
            plan_.sync(dev);
            return false;
          }
          if (!launch_stage_block_range(0, 0, 1, n_blocks)) return false;
        }
        for (int s = 0; s < kNumStages; ++s) {
          const int bk = s & 1;
          const int nbk = 1 - bk;
          if (s + 1 < kNumStages) {
            if (!prep_stage_blocks(s + 1, nbk, 0, n_blocks)) {
              plan_.sync(dev);
              return false;
            }
          } else {
            // Overlap zeroing the idle bank (nbk) while the final stage (s == 9) runs on TPU!
            if (bank_dirty[nbk]) {
              zero_exp_bank_parallel(nbk);
              bank_dirty[nbk] = false;
            }
          }
          if (plan_.sync(dev) != BM_SUCCESS) return false;
          if (s + 1 < kNumStages) {
            if (!launch_stage_block_range(s + 1, nbk, 0, n_blocks)) return false;
          }
          if (!read_cached(pf_exp_y_buf[bk], pf_exp_y_vaddr[bk],
                           qsa_compressed[s].data() + size_t(qsa_groups_done) * 128,
                           stage_y_need)) {
            return false;
          }
          sync_qsa_compressed_bf16(s, size_t(qsa_groups_done), size_t(n_blocks * batch_g));
        }
      } else {
        struct PrecompJob {
          int s;
          int g;
        };
        std::vector<PrecompJob> pjobs;
        pjobs.reserve(size_t(kNumStages) * size_t((target_g - qsa_groups_done) / batch_g + 1));
        for (int s = 0; s < kNumStages; ++s) {
          for (int g = qsa_groups_done; g + batch_g <= target_g; g += batch_g) {
            pjobs.push_back(PrecompJob{s, g});
          }
        }
        std::vector<uint16_t> straddle_tmp;
        auto prep_job = [&](const PrecompJob& jb, int bk) -> bool {
          if (mix_inv_b > 0 && !mix_inv_done[jb.s]) {
            if (bm_mem_invalidate_partial_device_mem(dev, &dev_mixed_hist[jb.s],
                                                     static_cast<unsigned int>(mix_off_b),
                                                     static_cast<unsigned int>(mix_inv_b)) != BM_SUCCESS) {
              return false;
            }
            mix_inv_done[jb.s] = true;
          }
          const int t0 = jb.g * kQsaGroup;
          const uint16_t* batch_src = nullptr;
          if (t0 >= orig_synced) {
            batch_src = static_cast<const uint16_t*>(dev_mixed_hist_vaddr[jb.s]) + size_t(t0) * kHidden;
          } else if (t0 + N <= orig_synced) {
            batch_src = mixed_hist[jb.s].data() + size_t(t0 - orig_hbase) * kHidden;
          } else {
            straddle_tmp.resize(size_t(N) * kHidden);
            const int n1 = orig_synced - t0;
            const int n2 = N - n1;
            std::memcpy(straddle_tmp.data(),
                        mixed_hist[jb.s].data() + size_t(t0 - orig_hbase) * kHidden,
                        size_t(n1) * kHidden * 2);
            std::memcpy(straddle_tmp.data() + size_t(n1) * kHidden,
                        static_cast<const uint16_t*>(dev_mixed_hist_vaddr[jb.s]) + size_t(orig_synced) * kHidden,
                        size_t(n2) * kHidden * 2);
            batch_src = straddle_tmp.data();
          }
          const float* cb = cos_hist.data() + size_t(t0 - orig_hbase) * kRopeDim;
          const float* sb = sin_hist.data() + size_t(t0 - orig_hbase) * kRopeDim;
          prep_qsa_group_bank(bk, batch_src, cb, sb, prep_nt);
          return true;
        };

        if (!pjobs.empty()) {
          if (!prep_job(pjobs[0], 0)) return false;
          if (!launch_qsa_group_bank(pjobs[0].s, 0)) return false;
          const size_t k_elem_b = qsa_group_is_bf16 ? 2u : 4u;
          const size_t k_out_bytes = size_t(batch_g) * 128u * k_elem_b;
          std::vector<uint16_t> tmp_k_bf16;
          if (qsa_group_is_bf16) tmp_k_bf16.resize(size_t(batch_g) * 128u);
          for (size_t ji = 0; ji < pjobs.size(); ++ji) {
            const int bk = int(ji & 1u);
            const int nbk = 1 - bk;
            if (ji + 1 < pjobs.size()) {
              if (!prep_job(pjobs[ji + 1], nbk)) {
                plan_.sync(dev);
                return false;
              }
            }
            if (plan_.sync(dev) != BM_SUCCESS) return false;
            if (ji + 1 < pjobs.size()) {
              if (!launch_qsa_group_bank(pjobs[ji + 1].s, nbk)) return false;
            }
            if (qsa_group_is_bf16) {
              if (!read_cached(pf_qsa_k_buf[bk], pf_qsa_k_vaddr[bk], tmp_k_bf16.data(), k_out_bytes)) {
                return false;
              }
              std::memcpy(qsa_compressed_bf16[pjobs[ji].s].data() + size_t(pjobs[ji].g) * 128u,
                          tmp_k_bf16.data(), k_out_bytes);
              float* dst_f = qsa_compressed[pjobs[ji].s].data() + size_t(pjobs[ji].g) * 128u;
              for (size_t k = 0; k < tmp_k_bf16.size(); ++k) dst_f[k] = bf16_to_f32(tmp_k_bf16[k]);
            } else {
              if (!read_cached(pf_qsa_k_buf[bk], pf_qsa_k_vaddr[bk],
                               qsa_compressed[pjobs[ji].s].data() + size_t(pjobs[ji].g) * 128,
                               k_out_bytes)) {
                return false;
              }
              sync_qsa_compressed_bf16(pjobs[ji].s, size_t(pjobs[ji].g), size_t(batch_g));
            }
          }
        }
      }
      if (bg_inv.joinable()) bg_inv.join();
      if (bg_copy.joinable()) bg_copy.join();
      if (!bg_ok.load(std::memory_order_acquire)) return false;
      if (mix_inv_b > 0) {
        for (int s = 0; s < kNumStages; ++s) {
          if (!mix_inv_done[s]) {
            if (bm_mem_invalidate_partial_device_mem(dev, &dev_mixed_hist[s],
                                                     static_cast<unsigned int>(mix_off_b),
                                                     static_cast<unsigned int>(mix_inv_b)) != BM_SUCCESS) {
              return false;
            }
          }
        }
      }

      // 3) Advance live host history state cleanly to (new_base, target_g)
      for (int s = 0; s < kNumStages; ++s) {
        if (eff_tail == 0) {
          mixed_hist[s].clear();
        } else if (new_base >= orig_synced) {
          mixed_hist[s].resize(size_t(eff_tail) * kHidden);
          std::memcpy(mixed_hist[s].data(),
                      static_cast<const uint16_t*>(dev_mixed_hist_vaddr[s]) + size_t(new_base) * kHidden,
                      size_t(eff_tail) * kHidden * 2);
        } else {
          const int drop = new_base - orig_hbase;
          if (drop > 0) {
            mixed_hist[s].erase(mixed_hist[s].begin(), mixed_hist[s].begin() + ptrdiff_t(size_t(drop) * kHidden));
          }
          if (orig_synced < length) {
            const uint16_t* tail_src = static_cast<const uint16_t*>(dev_mixed_hist_vaddr[s]) + size_t(orig_synced) * kHidden;
            mixed_hist[s].insert(mixed_hist[s].end(), tail_src, tail_src + size_t(length - orig_synced) * kHidden);
          }
        }
      }
      const int drop_cs = new_base - orig_hbase;
      if (drop_cs > 0) {
        cos_hist.erase(cos_hist.begin(), cos_hist.begin() + ptrdiff_t(size_t(drop_cs) * kRopeDim));
        sin_hist.erase(sin_hist.begin(), sin_hist.begin() + ptrdiff_t(size_t(drop_cs) * kRopeDim));
      }
      hist_base = new_base;
      qsa_groups_done = target_g;
      host_hist_synced = length;
    } else {
      if (!ensure_host_hist_synced()) return false;
      // Cached ION mmap read for 30 MiB rec_buf (4-thread parallel vs 30x slow CDMA d2s)
      for (int i = 0; i < kNumLinear; ++i) {
        if (bm_mem_invalidate_partial_device_mem(dev, &rec_buf[i], 0, static_cast<unsigned int>(rec_b)) != BM_SUCCESS) {
          return false;
        }
      }
      auto copy_rec_range = [&](int lo, int hi) {
        for (int i = lo; i < hi; ++i) {
          std::memcpy(p_rec + size_t(i) * rec_b, rec_vaddr[i], rec_b);
        }
      };
      if (pool4.started && pool4.num_threads > 1) {
        pool4.run_n(4, [&](int tid, int nt) {
          copy_rec_range((kNumLinear * tid) / nt, (kNumLinear * (tid + 1)) / nt);
        });
      } else {
        copy_rec_range(0, kNumLinear);
      }

      if (length > 0) {
        if (host_kv_len == length) {
          auto copy_kv_range = [&](int lo, int hi) {
            for (int kvi = lo; kvi < hi; ++kvi) {
              const int s = kvi / 2;
              uint8_t* out_p = p_kv + size_t(kvi) * kv_b;
              if ((kvi & 1) == 0) host_hk[s].copy_rows_to(0, out_p, size_t(length));
              else host_hv[s].copy_rows_to(0, out_p, size_t(length));
            }
          };
          if (length >= 1024 && pool4.started && pool4.num_threads > 1) {
            pool4.run_n(4, [&](int tid, int nt) {
              copy_kv_range((kNumStages * 2 * tid) / nt, (kNumStages * 2 * (tid + 1)) / nt);
            });
          } else {
            copy_kv_range(0, kNumStages * 2);
          }
        } else {
          if (length > max_stage_win) return false;
          for (int s = 0; s < kNumStages; ++s) {
            if (bm_mem_invalidate_partial_device_mem(dev, &hk_buf[s], 0, static_cast<unsigned int>(kv_b)) != BM_SUCCESS ||
                bm_mem_invalidate_partial_device_mem(dev, &hv_buf[s], 0, static_cast<unsigned int>(kv_b)) != BM_SUCCESS) {
              return false;
            }
          }
          auto copy_dev_kv = [&](int lo, int hi) {
            for (int kvi = lo; kvi < hi; ++kvi) {
              const int s = kvi / 2;
              std::memcpy(p_kv + size_t(kvi) * kv_b, (kvi & 1) ? hv_vaddr[s] : hk_vaddr[s], kv_b);
            }
          };
          if (length >= 512 && pool4.started && pool4.num_threads > 1) {
            pool4.run_n(4, [&](int tid, int nt) {
              copy_dev_kv((kNumStages * 2 * tid) / nt, (kNumStages * 2 * (tid + 1)) / nt);
            });
          } else {
            copy_dev_kv(0, kNumStages * 2);
          }
        }
      }
    }

    // Write header, conv_stage, ple_hist, remaining tail history, and QSA compressed keys
    SnapHeader hdr{kSnapMagic, length, position, ple_prev[0], ple_prev[1], qsa_groups_done, hist_base};
    std::memcpy(p_hdr, &hdr, sizeof(hdr));
    for (int s = 0; s < kNumStages; ++s) {
      if (bm_memcpy_d2s_partial(dev, p_conv + size_t(s) * conv_b, conv_stage_buf[conv_bank][s],
                                static_cast<unsigned int>(conv_b)) != BM_SUCCESS) {
        return false;
      }
    }
    if (bm_memcpy_d2s_partial(dev, p_ple, ple_hist_buf[ple_bank], static_cast<unsigned int>(ple_b)) != BM_SUCCESS) {
      return false;
    }
    if (length > 0 && eff_tail > 0) {
      const size_t mx_b = size_t(eff_tail) * kHidden * 2;
      for (int s = 0; s < kNumStages; ++s) {
        std::memcpy(p_tail_mx + size_t(s) * mx_b, mixed_hist[s].data(), mx_b);
      }
      const size_t cs_b = size_t(eff_tail) * kRopeDim * 4;
      std::memcpy(p_tail_cs, cos_hist.data(), cs_b);
      std::memcpy(p_tail_cs + cs_b, sin_hist.data(), cs_b);
    }
    if (qsa_groups_done > 0) {
      const size_t qb = size_t(qsa_groups_done) * 128 * 4;
      for (int s = 0; s < kNumStages; ++s) {
        std::memcpy(p_qsa_k + size_t(s) * qb, qsa_compressed[s].data(), qb);
      }
    }
    const size_t written = size_t(p_qsa_k - dst) + size_t(kNumStages) * size_t(qsa_groups_done) * 128 * 4;
    return written == need;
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
    for (int s = 0; s < kNumStages; ++s) {
      size_t b = size_t(kLinearPerStage) * kConvDim * kConvK * 2;
      if (bm_memcpy_s2d_partial(dev, conv_stage_buf[0][s], const_cast<uint8_t*>(p), static_cast<unsigned int>(b)) != BM_SUCCESS) {
        failed = true;
        return false;
      }
      p += b;
    }
    // O4: Cached ION mmap write + flush for 30 MiB rec_buf (4-thread parallel vs 30x slow CDMA s2d)
    const size_t rec_b = kRecElems * 2;
    const uint8_t* p_rec = p;
    auto write_rec_range = [&](int lo, int hi) {
      for (int i = lo; i < hi; ++i) {
        std::memcpy(rec_vaddr[i], p_rec + size_t(i) * rec_b, rec_b);
      }
    };
    if (pool4.started && pool4.num_threads > 1) {
      pool4.run_n(4, [&](int tid, int nt) {
        write_rec_range((kNumLinear * tid) / nt, (kNumLinear * (tid + 1)) / nt);
      });
    } else {
      write_rec_range(0, kNumLinear);
    }
    for (int i = 0; i < kNumLinear; ++i) {
      if (!flush_cached(rec_buf[i], rec_b)) {
        failed = true;
        return false;
      }
    }
    p += size_t(kNumLinear) * rec_b;
    {
      size_t b = kResDim * kPleHistCols * 2;
      if (bm_memcpy_s2d_partial(dev, ple_hist_buf[0], const_cast<uint8_t*>(p), static_cast<unsigned int>(b)) != BM_SUCCESS) {
        failed = true;
        return false;
      }
      p += b;
    }
    const size_t kv_dev_bytes = size_t(kv_dev_cap) * kKvRowBytes;
    const size_t kv_b = size_t(hdr.length) * kKvRowBytes;
    const uint8_t* p_kv = p;
    bool restored_ion_kv = false;
    if (hdr.length > kQsaExactThreshold) {
      if (ion_kv_default_enabled && qsa_kv_gather_net &&
          ensure_ion_kv_capacity_with_headroom(hdr.length + 1, kIonKvDecodeHeadroom)) {
        // O6: Direct S2D upload from snapshot buffer into ION-resident 128K KV archive (skips 800 MiB Host copy
        // AND eliminates the 385 ms step0 archive upload penalty on 40K Prefix Cache hits!)
        bool s2d_ok = true;
        for (int s = 0; s2d_ok && s < kNumStages; ++s) {
          host_hk[s].clear(3);
          host_hv[s].clear(3);
          const uint8_t* sp_k = p_kv + size_t(s * 2 + 0) * kv_b;
          const uint8_t* sp_v = p_kv + size_t(s * 2 + 1) * kv_b;
          if (bm_memcpy_s2d_partial(dev, view_mem(ion_hk_arch[s], 0, kv_b), const_cast<uint8_t*>(sp_k),
                                    static_cast<unsigned int>(kv_b)) != BM_SUCCESS ||
              bm_memcpy_s2d_partial(dev, view_mem(ion_hv_arch[s], 0, kv_b), const_cast<uint8_t*>(sp_v),
                                    static_cast<unsigned int>(kv_b)) != BM_SUCCESS) {
            s2d_ok = false;
          }
        }
        if (s2d_ok) {
          // Reset sliding zero watermark to hdr.length so any stale rows from a prior longer session
          // or uninitialized tail rows in the partial 4-row block are guaranteed zeroed before gather.
          ion_kv_zeroed_end = hdr.length;
          if (!ensure_ion_kv_zeroed_upto(hdr.length + 1, hdr.length, /*latch_fault=*/false)) {
            s2d_ok = false;
          }
        }
        if (s2d_ok) {
          ion_kv_dirty_rows = hdr.length;
          restored_ion_kv = true;
        } else {
          free_active_ion_kv();
        }
      }
      if (!restored_ion_kv) {
        // O4: For Host-RAM QSA snapshots (len > 2051), skip 46 MiB hk_buf/hv_buf zero+flush AND 16 MiB qsa_sel_k zero!
        for (int s = 0; s < kNumStages; ++s) {
          host_hk[s].resize_rows(size_t(hdr.length));
          host_hv[s].resize_rows(size_t(hdr.length));
        }
        auto restore_host_kv = [&](int lo, int hi) {
          for (int kvi = lo; kvi < hi; ++kvi) {
            const int s = kvi / 2;
            const uint8_t* sp = p_kv + size_t(kvi) * kv_b;
            if ((kvi & 1) == 0) host_hk[s].write_rows(0, sp, size_t(hdr.length));
            else host_hv[s].write_rows(0, sp, size_t(hdr.length));
          }
        };
        if (pool4.started && pool4.num_threads > 1) {
          pool4.run_n(4, [&](int tid, int nt) {
            restore_host_kv((kNumStages * 2 * tid) / nt, (kNumStages * 2 * (tid + 1)) / nt);
          });
        } else {
          restore_host_kv(0, kNumStages * 2);
        }
      }
      p += size_t(kNumStages) * 2 * kv_b;
    } else {
      for (int s = 0; s < kNumStages; ++s) {
        host_hk[s].clear(3);
        host_hv[s].clear(3);
      }
      auto restore_dev_kv = [&](int lo, int hi) {
        for (int kvi = lo; kvi < hi; ++kvi) {
          const int s = kvi / 2;
          uint8_t* dp = static_cast<uint8_t*>((kvi & 1) ? hv_vaddr[s] : hk_vaddr[s]);
          if (kv_b > 0) std::memcpy(dp, p_kv + size_t(kvi) * kv_b, kv_b);
          if (kv_dev_bytes > kv_b) std::memset(dp + kv_b, 0, kv_dev_bytes - kv_b);
        }
      };
      if (pool4.started && pool4.num_threads > 1) {
        pool4.run_n(4, [&](int tid, int nt) {
          restore_dev_kv((kNumStages * 2 * tid) / nt, (kNumStages * 2 * (tid + 1)) / nt);
        });
      } else {
        restore_dev_kv(0, kNumStages * 2);
      }
      for (int s = 0; s < kNumStages; ++s) {
        if (!flush_cached(hk_buf[s], kv_dev_bytes) || !flush_cached(hv_buf[s], kv_dev_bytes)) {
          failed = true;
          return false;
        }
      }
      p += size_t(kNumStages) * 2 * kv_b;
    }
    host_kv_len = (hdr.length > kQsaExactThreshold && !restored_ion_kv) ? hdr.length : 0;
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
      qsa_prev_top[s].clear();
      qsa_compressed[s].clear();
      qsa_compressed_bf16[s].clear();
      if (qsa_groups_done > 0) {
        ensure_qsa_compressed_rows(s, size_t(qsa_groups_done));
        size_t qb = size_t(qsa_groups_done) * 128 * 4;
        std::memcpy(qsa_compressed[s].data(), p, qb);
        sync_qsa_compressed_bf16(s, 0, size_t(qsa_groups_done));
        p += qb;
      }
    }
    invalidate_qsa_slot_cache();
    invalidate_dec_mask_cache();
    qsa_tail_valid_start = -1;
    qsa_tail_valid_rows = 0;
    ion_kv_archived_len = restored_ion_kv ? hdr.length : 0;
    ion_qsa_keys_synced = 0;
    if (hdr.length <= kQsaExactThreshold && ion_kv_active) {
      free_active_ion_kv();
    } else if (ion_kv_active && ion_qsa_keys_cap > 0) {
      const size_t qk_b = align_4k(size_t(ion_qsa_keys_cap) * 128u * 2u);
      const size_t valid_kb = size_t(std::min(qsa_groups_done, ion_qsa_keys_cap)) * 128u * 2u;
      for (int s = 0; s < kNumStages; ++s) {
        if (ion_qsa_keys_vaddr[s]) {
          uint8_t* dst = static_cast<uint8_t*>(ion_qsa_keys_vaddr[s]);
          if (restored_ion_kv && valid_kb > 0) {
            std::memcpy(dst, qsa_compressed_bf16[s].data(), valid_kb);
          }
          if (qk_b > (restored_ion_kv ? valid_kb : 0u)) {
            const size_t z_off = restored_ion_kv ? valid_kb : 0u;
            std::memset(dst + z_off, 0, qk_b - z_off);
          }
          if (!flush_cached(ion_qsa_keys[s], qk_b)) {
            failed = true;
            return false;
          }
        }
      }
      if (restored_ion_kv) ion_qsa_keys_synced = qsa_groups_done;
    }
    if (hdr.length <= kQsaExactThreshold && use_tpu_qsa_select) {
      std::memset(qsa_sel_k_vaddr, 0, size_t(qsa_max_groups) * 128 * 4);
      cpu_dsb_sy();
    }
    return true;
  }
};

}  // namespace

extern "C" {

void* cv_q4f_open(const char* path, int dev_id, int eos_id, int capacity) {
  return cv_q4f_open_with_cores(path, dev_id, eos_id, capacity, nullptr, 0, 0);
}

void* cv_q4f_open_with_cores(const char* path, int dev_id, int eos_id,
                              int capacity, const int* ids, int count, int declared) {
  std::unique_ptr<FastEngine> e(new (std::nothrow) FastEngine);
  if (!e || !path || capacity < 64 || capacity > kMaxCapacity) return nullptr;
  e->eos_id = eos_id;
  e->capacity = capacity;
  e->trace = (std::getenv("CV84X6_Q4F_TRACE") != nullptr && std::getenv("CV84X6_Q4F_TRACE")[0] == '1');
  e->sync_each = (std::getenv("CV84X6_Q4F_SYNC_STEP") != nullptr && std::getenv("CV84X6_Q4F_SYNC_STEP")[0] == '1');
  e->profile_ops = (std::getenv("CV84X6_Q4F_PROFILE_OPS") != nullptr && std::getenv("CV84X6_Q4F_PROFILE_OPS")[0] == '1');
  e->profile = e->profile_ops || (std::getenv("CV84X6_Q4F_PROFILE") != nullptr && std::getenv("CV84X6_Q4F_PROFILE")[0] == '1');
  if (!e->plan_.configure(ids, count, declared)) return nullptr;
  e->dev = cv84x6::resident_handle(dev_id, e->plan_);
  if (!e->dev) return nullptr;
  e->rt = bmrt_create(e->dev);
  if (!e->rt) return nullptr;
  bmrt_set_flags(e->rt, BM_RUNTIME_SHARE_MEM);
  if (!bmrt_load_bmodel(e->rt, path)) return nullptr;

  // Collect loaded network names up front so probing optional graphs never
  // triggers noisy `WRONG:net name:... invalid` stderr messages from libbmrt.
  std::unordered_set<std::string> net_names;
  if (!e->plan_.inspect(e->rt, [&](const char* name, const bm_net_info_t*) {
        net_names.emplace(name);
      }, cv84x6::LaunchPlan::Legacy::Vision)) {
    return nullptr;
  }
  auto req_net = [&](const std::string& name) -> const bm_net_info_t* {
    const bm_net_info_t* n = net_names.count(name) ? bmrt_get_network_info(e->rt, name.c_str()) : nullptr;
    if (!n) std::fprintf(stderr, "[q4f] missing net: %s\n", name.c_str());
    return n;
  };
  auto opt_net = [&](const std::string& name) -> const bm_net_info_t* {
    return net_names.count(name) ? bmrt_get_network_info(e->rt, name.c_str()) : nullptr;
  };

  if (opt_net("qwen4_shift_head") != nullptr) {
    e->use_shift_stage = true;
    e->conv_packed = true;
    e->shift_head_net = req_net("qwen4_shift_head");
    e->shift_tail_net = req_net("qwen4_shift_tail");
    if (!e->shift_head_net || e->shift_head_net->stage_num < 1 ||
        !e->shift_tail_net || e->shift_tail_net->stage_num < 1) {
      return nullptr;
    }
    for (int s = 0; s < kNumStages - 1; ++s) {
      e->shift_stage_net[s] = req_net("qwen4_shift_stage_" + std::to_string(s));
      if (!e->shift_stage_net[s] || e->shift_stage_net[s]->stage_num < 1) return nullptr;
      for (int st = 0; st < e->shift_stage_net[s]->stage_num; ++st) {
        int win = e->shift_stage_net[s]->stages[st].input_shapes[3].dims[1];
        e->stage_wins[s].push_back(win);
      }
      if (e->stage_wins[s].empty()) return nullptr;
      if (s == 0) e->max_stage_win = e->stage_wins[0].back();
      else if (e->stage_wins[s].back() != e->max_stage_win) return nullptr;
    }
    for (int st = 0; st < e->shift_tail_net->stage_num; ++st) {
      int win = e->shift_tail_net->stages[st].input_shapes[3].dims[1];
      e->stage_wins[kNumStages - 1].push_back(win);
    }
    if (e->stage_wins[kNumStages - 1].empty() ||
        e->stage_wins[kNumStages - 1].back() != e->max_stage_win) {
      return nullptr;
    }
    for (int s = 0; s < kNumStages; ++s) {
      e->qsa_group_net[s] = req_net("qsa_group_" + std::to_string(s * 4 + 3));
      if (!e->qsa_group_net[s]) return nullptr;
    }
  } else {
    for (int s = 0; s < kNumStages; ++s) {
      e->stage_net[s] = req_net("qwen4_stage_" + std::to_string(s));
      if (!e->stage_net[s] || e->stage_net[s]->stage_num < 1) return nullptr;
      const bool s_packed = (e->stage_net[s]->input_num == (s == 0 ? 12 : 10));
      if (s == 0) {
        e->conv_packed = s_packed;
      } else if (s_packed != e->conv_packed) {
        return nullptr;
      }
      const int hk_idx = s_packed ? 8 : 10;
      for (int st = 0; st < e->stage_net[s]->stage_num; ++st) {
        int win = e->stage_net[s]->stages[st].input_shapes[hk_idx].dims[1];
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
  }
  e->qsa_group_is_bf16 = (e->qsa_group_net[0]->input_dtypes[0] == BM_BFLOAT16);
  e->qsa_group_cs_is_bf16 = (e->qsa_group_net[0]->input_dtypes[1] == BM_BFLOAT16);
  for (int s = 1; s < kNumStages; ++s) {
    if ((e->qsa_group_net[s]->input_dtypes[0] == BM_BFLOAT16) != e->qsa_group_is_bf16 ||
        (e->qsa_group_net[s]->input_dtypes[1] == BM_BFLOAT16) != e->qsa_group_cs_is_bf16) {
      return nullptr;
    }
  }
  e->qsa_kv_gather_net = opt_net("qwen4_qsa_kv_gather");
  if (e->qsa_kv_gather_net && e->qsa_kv_gather_net->stage_num >= 1) {
    for (int st = 0; st < e->qsa_kv_gather_net->stage_num; ++st) {
      const int g_arch = e->qsa_kv_gather_net->stages[st].input_shapes[0].dims[0];
      const int n_sel = e->qsa_kv_gather_net->stages[st].input_shapes[2].dims[0];
      if (g_arch > 0 && n_sel > 0) {
        e->qsa_kv_gather_configs.emplace_back(g_arch, n_sel);
        if (std::find(e->qsa_kv_gather_arch_groups.begin(), e->qsa_kv_gather_arch_groups.end(), g_arch) ==
            e->qsa_kv_gather_arch_groups.end()) {
          e->qsa_kv_gather_arch_groups.push_back(g_arch);
        }
      }
    }
    std::sort(e->qsa_kv_gather_arch_groups.begin(), e->qsa_kv_gather_arch_groups.end());
    e->qsa_fa_net = opt_net("qwen4_qsa_fa");
    if (e->qsa_fa_net) {
      if (!e->use_shift_stage || !e->valid_window(e->qsa_fa_net, opt_net("qwen4_cb_fa_2304"), 1))
        return nullptr;
      for (int i = 0; i < kNumStages; ++i) {
        const bool last = i == kNumStages - 1;
        const auto* ref = last ? e->shift_tail_net : e->shift_stage_net[i];
        const auto* net = opt_net(last ? "qwen4_qsa_shift_tail" : "qwen4_qsa_shift_stage_" + std::to_string(i));
        if (!e->valid_window(net, ref, 3)) return nullptr;
        e->qsa_shift_net[i] = net;
      }
    }
  }
  {
    const char* ikv_env = std::getenv("CV_Q4F_ION_KV");
    std::string ikv_mode = (ikv_env && ikv_env[0]) ? std::string(ikv_env) : std::string("auto");
    const bool has_kvg = (e->qsa_kv_gather_net != nullptr && !e->qsa_kv_gather_arch_groups.empty());
    if (ikv_mode == "0" || ikv_mode == "off") {
      e->ion_kv_default_enabled = false;
    } else if (ikv_mode == "1" || ikv_mode == "on") {
      e->ion_kv_default_enabled = has_kvg;
    } else {
      const uint64_t free_ion = read_ion_npu_free_bytes();
      e->ion_kv_default_enabled = has_kvg && (free_ion == 0 || free_ion >= (4ull << 30));
    }
  }
  const int min_required_win = std::min(capacity, kQsaExactThreshold);
  if (e->max_stage_win < min_required_win || e->max_stage_win >= kMaskStrideElems) {
    return nullptr;
  }
  e->lm_head_net = req_net("qwen4_lm_head");
  e->qsa_select_net = opt_net("qsa_select");
  e->vis_stem_net = req_net("qwen4_vision_stem");
  e->vis_merger_net = req_net("qwen4_vision_merger");
  if (!e->lm_head_net || !e->vis_stem_net || !e->vis_merger_net) {
    return nullptr;
  }
  for (int i = 0; i < kVisionDepth; ++i) {
    e->vis_layer_net[i] = req_net("qwen4_vision_" + std::to_string(i));
    if (!e->vis_layer_net[i]) return nullptr;
  }

  // Shifted decode uses the same BF16 score table and host top-k as
  // prefill. Upgraded volumes omit the unused dynamic HAU fallback.
  if (e->qsa_select_net) {
    e->qsa_max_groups = e->qsa_select_net->stages[0].input_shapes[1].dims[0];
  } else {
    const auto* score = opt_net("qwen4_qsa_score");
    if (!e->use_shift_stage || !score || score->stage_num < 1 || score->input_num != 2 ||
        score->input_dtypes[0] != BM_BFLOAT16 || score->input_dtypes[1] != BM_BFLOAT16 ||
        score->output_num != 1 || score->output_dtypes[0] != BM_BFLOAT16) return nullptr;
    e->qsa_max_groups = 0;
    for (int i = 0; i < score->stage_num; ++i) {
      const auto& keys = score->stages[i].input_shapes[1];
      if (keys.num_dims != 2 || keys.dims[1] != 128 || keys.dims[0] <= 0 ||
          keys.dims[0] > 32768) return nullptr;
      e->qsa_max_groups = std::max(e->qsa_max_groups, keys.dims[0]);
    }
  }
  if (e->qsa_max_groups <= 0 || e->qsa_max_groups * kQsaGroup < capacity) {
    std::fprintf(stderr, "[q4f] qsa_select groups=%d too small for capacity=%d\n", e->qsa_max_groups, capacity);
    return nullptr;
  }
  const char* tpu_sel_env = std::getenv("CV_Q4F_TPU_QSA_SELECT");
  e->use_tpu_qsa_select = e->qsa_select_net && (tpu_sel_env && std::strcmp(tpu_sel_env, "1") == 0);
  const char* no_incr_env = std::getenv("CV_Q4F_NO_INCR_QSA_GATHER");
  e->use_incr_qsa_gather = !(no_incr_env && std::strcmp(no_incr_env, "1") == 0);
  const char* no_qpf_ov_env = std::getenv("CV_Q4F_NO_QSA_PF_OVERLAP");
  e->use_qsa_pf_overlap = !(no_qpf_ov_env && std::strcmp(no_qpf_ov_env, "1") == 0);
  const char* no_sprec_env = std::getenv("CV_Q4F_NO_SNAP_PRECOMPRESS");
  e->snap_precompress_enabled = !(no_sprec_env && std::strcmp(no_sprec_env, "1") == 0);
  const char* topk_th_env = std::getenv("CV_Q4F_TOPK_THREADS");
  if (topk_th_env && topk_th_env[0]) {
    e->topk_mt_threads = std::max(1, std::atoi(topk_th_env));
  }
  const char* ov_log_env = std::getenv("CV_Q4F_LOG_QSA_OVERLAP");
  e->log_qsa_overlap = (ov_log_env && std::strcmp(ov_log_env, "1") == 0);
  if (!e->setup_lm(kResDim, kVocab, kVocab, true)) return nullptr;
  e->conv_is_channel_last = e->conv_packed || (!e->use_shift_stage && e->stage_net[0]->stages[0].input_shapes[1].dims[1] == kConvK);

  // Auto-detect batched static Prefill graphs (backwards compatible with 51/61/73-net BModels)
  const char* no_bpf_env = std::getenv("CV84X6_Q4F_NO_BATCHED_PREFILL");
  const bool allow_bpf = !(no_bpf_env && std::strcmp(no_bpf_env, "1") == 0);
  const char* cap_env = std::getenv("CV_Q4F_MOE_EXPERT_CAP");
  if (cap_env && cap_env[0]) {
    e->pf_moe_expert_cap = std::max(1, std::atoi(cap_env));
  }
  if (allow_bpf && opt_net("qwen4_pf_gdn") != nullptr && opt_net("qwen4_pf_L0_pre") != nullptr) {
    // Decoupled static GDN + MoE batched prefill:
    //   v3 (preferred): weight-free static IO_TAG `qwen4_pf_expert_mlp` (+ optional `_2x`)
    //                   reading unsplit mi=512 weights zero-copy from `qwen4_stage_s` coeff_mem.
    //   v2 (legacy):    per-layer `qwen4_pf_L{0..39}_moe` dynamic FW_BMNET_MLP (cap=16).
    e->pf_gdn_net = opt_net("qwen4_pf_gdn");
    e->pf_hc_add_net = opt_net("qwen4_pf_hc_add");
    e->pf_fa_net = opt_net("qwen4_pf_fa");
    e->pf_expert_mlp_net = opt_net("qwen4_pf_expert_mlp");
    e->pf_expert_mlp_2x_net = opt_net("qwen4_pf_expert_mlp_2x");
    e->pf_expert_mlp_4x_net = opt_net("qwen4_pf_expert_mlp_4x");
    e->pf_row_gather_net = opt_net("qwen4_pf_row_gather");
    const bool has_exp_mlp = (e->pf_expert_mlp_net != nullptr && e->pf_expert_mlp_net->stage_num >= 1);
    e->exp_mlp_packed_scales = (has_exp_mlp && e->pf_expert_mlp_net->input_num == 5);
    e->exp_direct = has_exp_mlp && e->pf_expert_mlp_net->input_num == 3;
    if (e->exp_direct) {
      if (!e->use_shift_stage || !e->init_direct_mlp(1, e->pf_expert_mlp_net) ||
          !e->init_direct_mlp(2, e->pf_expert_mlp_2x_net) ||
          !e->init_direct_mlp(4, e->pf_expert_mlp_4x_net) ||
          !e->init_direct_mlp(8, opt_net("qwen4_pf_expert_mlp_8x")) ||
          !e->init_direct_mlp(12, opt_net("qwen4_pf_expert_mlp_12x"))) return nullptr;
      // These buckets define FP32 reduction order in the original 169-net model.
      e->pf_exp_lens = {16, 32, 64, 128, 256, 512, 1024};
      e->pf_exp_max_len = e->pf_exp_lens.back();
      if (e->direct_sizes[1].back() != e->pf_exp_max_len) return nullptr;
      if (const char* env = std::getenv("CV_Q4F_EXPERT_MAX_WIDTH")) {
        const int limit = std::atoi(env);
        if (limit != 1 && limit != 2 && limit != 4 && limit != 8 && limit != 12) return nullptr;
        for (int w = limit + 1; w <= 12; ++w) e->direct_sizes[w].clear();
      }
      e->expert_index.build(e->direct_sizes);
      if (const char* env = std::getenv("CV_Q4F_EXPERT_LAUNCH_ROWS"))
        e->direct_launch_rows = std::clamp(std::atoi(env), 0, 8192);
    }
    bool dec_ok = (e->pf_gdn_net && e->pf_gdn_net->stage_num >= 1 &&
                   e->pf_hc_add_net && e->pf_hc_add_net->stage_num >= 1 &&
                   e->pf_fa_net && e->pf_fa_net->stage_num >= 1);
    for (int lid = 0; dec_ok && lid < kNumStages * 4; ++lid) {
      e->pf_pre_net[lid] = opt_net("qwen4_pf_L" + std::to_string(lid) + "_pre");
      e->pf_mid_net[lid] = opt_net("qwen4_pf_L" + std::to_string(lid) + "_mid");
      if (!e->pf_pre_net[lid] || !e->pf_mid_net[lid] ||
          e->pf_pre_net[lid]->stage_num < 1 || e->pf_mid_net[lid]->stage_num < 1) {
        dec_ok = false;
      }
      if (!has_exp_mlp) {
        e->pf_moe_net[lid] = opt_net("qwen4_pf_L" + std::to_string(lid) + "_moe");
        if (!e->pf_moe_net[lid] || e->pf_moe_net[lid]->stage_num < 1) {
          dec_ok = false;
        }
      }
    }
    if (dec_ok) {
      const int n_st = e->pf_pre_net[0]->stage_num;
      for (int st = 0; st < n_st; ++st) {
        const int L = e->pf_pre_net[0]->stages[st].input_shapes[0].dims[1];
        if (L < 4 || (L % 4) != 0) dec_ok = false;
        e->pf_lens.push_back(L);
      }
      for (int st = 0; st < e->pf_gdn_net->stage_num; ++st) {
        const int gL = e->pf_gdn_net->stages[st].input_shapes[0].dims[1];
        if (gL < 4 || (gL % 4) != 0) dec_ok = false;
        e->pf_gdn_lens.push_back(gL);
      }
      if (has_exp_mlp) {
        if (!e->exp_direct) {
          for (int st = 0; st < e->pf_expert_mlp_net->stage_num; ++st) {
            const int M = e->pf_expert_mlp_net->stages[st].input_shapes[0].dims[1];
            if (M < 4) dec_ok = false;
            e->pf_exp_lens.push_back(M);
            if (M > e->pf_exp_max_len) e->pf_exp_max_len = M;
          }
          if (e->pf_expert_mlp_2x_net && e->pf_expert_mlp_2x_net->stage_num >= 1) {
            const int exp_2x_ins = e->exp_mlp_packed_scales ? 9 : 14;
            if (e->pf_expert_mlp_2x_net->input_num == exp_2x_ins) {
              for (int st = 0; st < e->pf_expert_mlp_2x_net->stage_num; ++st) {
                const int M = e->pf_expert_mlp_2x_net->stages[st].input_shapes[0].dims[1];
                e->pf_exp_2x_lens.push_back(M);
              }
            } else {
              e->pf_expert_mlp_2x_net = nullptr;
            }
          }
          if (e->pf_expert_mlp_4x_net && e->pf_expert_mlp_4x_net->stage_num >= 1) {
            if (e->exp_mlp_packed_scales && e->pf_expert_mlp_4x_net->input_num == 17) {
              for (int st = 0; st < e->pf_expert_mlp_4x_net->stage_num; ++st) {
                const int M = e->pf_expert_mlp_4x_net->stages[st].input_shapes[0].dims[1];
                e->pf_exp_4x_lens.push_back(M);
              }
            } else {
              e->pf_expert_mlp_4x_net = nullptr;
            }
          }
        }
        if (e->pf_row_gather_net && e->pf_row_gather_net->stage_num >= 1) {
          for (int st = 0; st < e->pf_row_gather_net->stage_num; ++st) {
            const int R = e->pf_row_gather_net->stages[st].input_shapes[1].dims[0];
            if (R > 0) e->pf_row_gather_lens.push_back(R);
          }
          std::sort(e->pf_row_gather_lens.begin(), e->pf_row_gather_lens.end());
        }
        // Resolve zero-copy unsplit mi=512 expert weight device addresses from stage/shift_stage coeff_mem
        constexpr size_t kMinWBytes = 256u * 512u * 1024u;
        constexpr size_t kMinDwBytes = 256u * 2048u * 256u;
        constexpr size_t kMinSBytes = 256u * 16u * 512u * 2u;
        auto resolve_coeff_group = [&](const std::string& net_name, const std::vector<int>& expected_lids) -> bool {
          int cnum = 0;
          const bm_coeff_info_t* ci = bmrt_get_coeff_info(e->rt, net_name.c_str(), 0, &cnum);
          if (!ci || cnum <= 0) return false;
          std::vector<uint64_t> gw, gs, uw, us, dw, ds;
          for (int i = 0; i < cnum; ++i) {
            const uint64_t addr = bm_mem_get_device_addr(ci[i].device_mem);
            const size_t sz = bm_mem_get_device_size(ci[i].device_mem);
            if (std::strcmp(ci[i].path, "tpu.Mlp.1") == 0 && sz >= kMinWBytes) gw.push_back(addr);
            else if (std::strcmp(ci[i].path, "tpu.Mlp.2") == 0 && sz >= kMinSBytes) gs.push_back(addr);
            else if (std::strcmp(ci[i].path, "tpu.Mlp.5") == 0 && sz >= kMinWBytes) uw.push_back(addr);
            else if (std::strcmp(ci[i].path, "tpu.Mlp.6") == 0 && sz >= kMinSBytes) us.push_back(addr);
            else if (std::strcmp(ci[i].path, "tpu.Mlp.9") == 0 && sz >= kMinDwBytes) dw.push_back(addr);
            else if (std::strcmp(ci[i].path, "tpu.Mlp.10") == 0 && sz >= kMinSBytes) ds.push_back(addr);
          }
          const size_t need = expected_lids.size();
          if (gw.size() != need || gs.size() != need || uw.size() != need ||
              us.size() != need || dw.size() != need || ds.size() != need) {
            std::fprintf(stderr,
                         "[q4f] %s coeff_info mismatch (need=%zu gw=%zu gs=%zu uw=%zu us=%zu dw=%zu ds=%zu)\n",
                         net_name.c_str(), need, gw.size(), gs.size(), uw.size(), us.size(), dw.size(), ds.size());
            return false;
          }
          for (size_t j = 0; j < need; ++j) {
            if (e->exp_direct && !cv84x6::q4expert::valid_offsets(
                    gw[j], gs[j], uw[j], us[j], dw[j], ds[j])) {
              std::fprintf(stderr, "[q4f] %s invalid direct expert offsets\n", net_name.c_str());
              return false;
            }
            auto& dst = e->layer_exp_coeff[expected_lids[j]];
            dst.gw = gw[j];
            dst.gs = gs[j];
            dst.uw = uw[j];
            dst.us = us[j];
            dst.dw = dw[j];
            dst.ds = ds[j];
          }
          return true;
        };
        if (e->use_shift_stage) {
          if (!resolve_coeff_group("qwen4_shift_head", {0, 1, 2})) dec_ok = false;
          for (int s = 0; dec_ok && s < kNumStages - 1; ++s) {
            const int b = 4 * s + 3;
            if (!resolve_coeff_group("qwen4_shift_stage_" + std::to_string(s), {b, b + 1, b + 2, b + 3})) {
              dec_ok = false;
            }
          }
          if (dec_ok && !resolve_coeff_group("qwen4_shift_tail", {39})) dec_ok = false;
        } else {
          for (int s = 0; dec_ok && s < kNumStages; ++s) {
            const int b = 4 * s;
            if (!resolve_coeff_group("qwen4_stage_" + std::to_string(s), {b, b + 1, b + 2, b + 3})) {
              dec_ok = false;
            }
          }
        }
      } else {
        const int n_mst = e->pf_moe_net[0]->stage_num;
        for (int st = 0; st < n_mst; ++st) {
          const int B = e->pf_moe_net[0]->stages[st].input_shapes[0].dims[1];
          if (B < 16) dec_ok = false;
          e->pf_moe_lens.push_back(B);
          if (B > e->pf_moe_max_len) e->pf_moe_max_len = B;
        }
        for (int lid = 0; dec_ok && lid < kNumStages * 4; ++lid) {
          if (e->pf_moe_net[lid]->stage_num != n_mst) dec_ok = false;
        }
      }
      if (e->pf_hc_add_net->stage_num != n_st) dec_ok = false;
      for (int lid = 0; dec_ok && lid < kNumStages * 4; ++lid) {
        if (e->pf_pre_net[lid]->stage_num != n_st ||
            e->pf_mid_net[lid]->stage_num != n_st) {
          dec_ok = false;
        }
      }
      for (int st = 0; dec_ok && st < e->pf_fa_net->stage_num; ++st) {
        const int mq = e->pf_fa_net->stages[st].input_shapes[0].dims[1];
        const int mk = e->pf_fa_net->stages[st].input_shapes[1].dims[1];
        e->pf_fa_configs.emplace_back(mq, mk);
        if (mq > e->pf_fa_max_mq) e->pf_fa_max_mq = mq;
        if (mk > e->pf_fa_max_mk) e->pf_fa_max_mk = mk;
      }
    }
    if (e->exp_direct && !dec_ok) return nullptr;
    const bool moe_ready = has_exp_mlp ? !e->pf_exp_lens.empty() : !e->pf_moe_lens.empty();
    if (dec_ok && !e->pf_lens.empty() && !e->pf_gdn_lens.empty() && moe_ready && !e->pf_fa_configs.empty()) {
      e->use_batched_prefill = true;
      e->use_decoupled_pf = true;
      e->use_expert_mlp_moe = has_exp_mlp;
      e->has_split_fa = true;
      e->pf_max_len = e->pf_lens.back();
      for (int s = 0; s < kNumStages; ++s) {
        e->pf_attn_pre_net[s] = e->pf_pre_net[s * 4 + 3];
      }
      const char* no_bqsa_env = std::getenv("CV84X6_Q4F_NO_BATCHED_QSA");
      if (!(no_bqsa_env && std::strcmp(no_bqsa_env, "1") == 0)) {
        e->qsa_score_net = opt_net("qwen4_qsa_score");
        bool bqsa_ok = (e->qsa_score_net != nullptr && e->qsa_score_net->stage_num >= 1);
        int grp_blen = 0;
        for (int s = 0; bqsa_ok && s < kNumStages; ++s) {
          if (e->qsa_group_net[s]->stage_num < 2) {
            bqsa_ok = false;
            break;
          }
          const int n1 = e->qsa_group_net[s]->stages[1].input_shapes[0].dims[0];
          if (n1 <= kQsaGroup || (n1 % kQsaGroup) != 0) {
            bqsa_ok = false;
            break;
          }
          if (s == 0) grp_blen = n1;
          else if (n1 != grp_blen) bqsa_ok = false;
        }
        if (bqsa_ok) {
          for (int st = 0; st < e->qsa_score_net->stage_num; ++st) {
            const int mq = e->qsa_score_net->stages[st].input_shapes[0].dims[0];
            const int gpad = e->qsa_score_net->stages[st].input_shapes[1].dims[0];
            e->qsa_score_configs.emplace_back(mq, gpad);
            if (gpad > e->qsa_score_max_gpad) e->qsa_score_max_gpad = gpad;
          }
          e->qsa_score_is_bf16 = (e->qsa_score_net->input_dtypes[0] == BM_BFLOAT16);
          e->qsa_score_output_is_bf16 = (e->qsa_score_net->output_dtypes[0] == BM_BFLOAT16);
          e->qsa_group_batch_len = grp_blen;
          const char* q1_env = std::getenv("CV_Q4F_QSA_GROUP_Q1");
          bool allow_q1 = !(q1_env && std::strcmp(q1_env, "0") == 0);
          bool all_have_q1 = allow_q1;
          for (int s = 0; all_have_q1 && s < kNumStages; ++s) {
            if (e->qsa_group_net[s]->stage_num < 3 ||
                e->qsa_group_net[s]->stages[2].input_shapes[0].dims[0] != 1 ||
                e->qsa_group_net[s]->stages[2].output_shapes[0].dims[0] != 1) {
              all_have_q1 = false;
            }
          }
          e->qsa_group_q1_stage = all_have_q1 ? 2 : -1;
          e->has_batched_qsa = !e->qsa_score_configs.empty();
          if (all_have_q1 && e->qsa_group_is_bf16 && !e->qsa_group_cs_is_bf16 &&
              e->qsa_score_is_bf16 && e->qsa_score_output_is_bf16) {
            int found = 0;
            for (int s = 0; s < kNumStages; ++s) {
              const auto* query = opt_net("qwen4_qsa_query_" + std::to_string(4 * s + 3));
              if (!query) continue;
              if (!e->valid_query(query)) return nullptr;
              e->qsa_query_net[s] = query;
              ++found;
            }
            if (found && found != kNumStages) return nullptr;
          }
        }
      }
      {
        const char* rg_env = std::getenv("CV_Q4F_TPU_ROW_GATHER");
        std::string rg_mode = (rg_env && rg_env[0]) ? std::string(rg_env) : std::string("auto");
        const bool has_rg = (e->pf_row_gather_net != nullptr && !e->pf_row_gather_lens.empty());
        if (!has_rg || rg_mode == "off" || rg_mode == "0") {
          e->tpu_row_gather_mode = 0;
        } else if (rg_mode == "all" || (rg_mode == "auto" && e->exp_direct)) {
          e->tpu_row_gather_mode = 2;
        } else {
          e->tpu_row_gather_mode = 1;  // auto or wave0: wave 0 on TPU (hides pf_mm_buf inv), waves 1+ on 6144-row CPU overlap (+13.5 tok/s on 10160)
        }
      }
      std::fprintf(stderr,
                   "[q4f] decoupled static prefill enabled: shift=%d ion_kv=%d max_L=%d min_L=%d gdn_max=%d moe=%s "
                   "(packed=%d max_M=%d 4x=%zu 2x=%zu tpu_rg=%d) fa=(max_mq=%d max_mk=%d) batched_qsa=%d "
                   "(bf16=%d/%d sc_out=%s q1=%d grp_N=%d max_G=%d)\n",
                   int(e->use_shift_stage), int(e->ion_kv_default_enabled),
                   e->pf_max_len, e->pf_lens.front(), e->pf_gdn_lens.back(),
                   e->use_expert_mlp_moe ? "a16_expert_mlp" : "cap16_mlp",
                   int(e->exp_mlp_packed_scales),
                   e->use_expert_mlp_moe ? e->pf_exp_max_len : e->pf_moe_max_len,
                   e->pf_exp_4x_lens.size(), e->pf_exp_2x_lens.size(), e->tpu_row_gather_mode,
                   e->pf_fa_max_mq, e->pf_fa_max_mk,
                   int(e->has_batched_qsa), int(e->qsa_group_is_bf16), int(e->qsa_score_is_bf16),
                   e->qsa_score_output_is_bf16 ? "bf16" : "f32",
                   int(e->qsa_group_q1_stage >= 0),
                   e->qsa_group_batch_len, e->qsa_score_max_gpad);
    }
  } else if (allow_bpf && opt_net("qwen4_pf_L0") != nullptr) {
    bool bpf_ok = true;
    for (int lid = 0; lid < kNumStages * 4; ++lid) {
      e->pf_layer_net[lid] = opt_net("qwen4_pf_L" + std::to_string(lid));
      if (!e->pf_layer_net[lid] || e->pf_layer_net[lid]->stage_num < 1) {
        bpf_ok = false;
        break;
      }
    }
    if (bpf_ok) {
      const int n_st = e->pf_layer_net[0]->stage_num;
      for (int st = 0; st < n_st; ++st) {
        const int L = e->pf_layer_net[0]->stages[st].input_shapes[0].dims[1];
        if (L < 64 || (L % 64) != 0) {
          bpf_ok = false;
          break;
        }
        e->pf_lens.push_back(L);
      }
      for (int lid = 1; bpf_ok && lid < kNumStages * 4; ++lid) {
        if (e->pf_layer_net[lid]->stage_num != n_st) {
          bpf_ok = false;
          break;
        }
        for (int st = 0; st < n_st; ++st) {
          if (e->pf_layer_net[lid]->stages[st].input_shapes[0].dims[1] != e->pf_lens[size_t(st)]) {
            bpf_ok = false;
            break;
          }
        }
      }
    }
    if (bpf_ok && !e->pf_lens.empty()) {
      e->use_batched_prefill = true;
      e->pf_max_len = e->pf_lens.back();
      // Optional split-FA graphs for warm causal (0 < pos < 2051) & Gate 2 QSA sparse prefill
      e->pf_fa_net = opt_net("qwen4_pf_fa");
      bool split_ok = (e->pf_fa_net != nullptr && e->pf_fa_net->stage_num >= 1);
      for (int s = 0; split_ok && s < kNumStages; ++s) {
        const int alid = s * 4 + 3;
        e->pf_attn_pre_net[s] = opt_net("qwen4_pf_L" + std::to_string(alid) + "_pre");
        e->pf_attn_post_net[s] = opt_net("qwen4_pf_L" + std::to_string(alid) + "_post");
        if (!e->pf_attn_pre_net[s] || !e->pf_attn_post_net[s] ||
            e->pf_attn_pre_net[s]->stage_num != int(e->pf_lens.size()) ||
            e->pf_attn_post_net[s]->stage_num != int(e->pf_lens.size())) {
          split_ok = false;
        }
      }
      if (split_ok) {
        for (int st = 0; st < e->pf_fa_net->stage_num; ++st) {
          const int mq = e->pf_fa_net->stages[st].input_shapes[0].dims[1];
          const int mk = e->pf_fa_net->stages[st].input_shapes[1].dims[1];
          e->pf_fa_configs.emplace_back(mq, mk);
          if (mq > e->pf_fa_max_mq) e->pf_fa_max_mq = mq;
          if (mk > e->pf_fa_max_mk) e->pf_fa_max_mk = mk;
        }
        e->has_split_fa = !e->pf_fa_configs.empty();
      }
      // Optional Gate 2 QSA batched prefill helpers: qwen4_qsa_score + 2-stage qsa_group (N=256)
      const char* no_bqsa_env = std::getenv("CV84X6_Q4F_NO_BATCHED_QSA");
      if (e->has_split_fa && !(no_bqsa_env && std::strcmp(no_bqsa_env, "1") == 0)) {
        e->qsa_score_net = opt_net("qwen4_qsa_score");
        bool bqsa_ok = (e->qsa_score_net != nullptr && e->qsa_score_net->stage_num >= 1);
        int grp_blen = 0;
        for (int s = 0; bqsa_ok && s < kNumStages; ++s) {
          if (e->qsa_group_net[s]->stage_num < 2) {
            bqsa_ok = false;
            break;
          }
          const int n1 = e->qsa_group_net[s]->stages[1].input_shapes[0].dims[0];
          if (n1 <= kQsaGroup || (n1 % kQsaGroup) != 0) {
            bqsa_ok = false;
            break;
          }
          if (s == 0) grp_blen = n1;
          else if (n1 != grp_blen) bqsa_ok = false;
        }
        if (bqsa_ok) {
          for (int st = 0; st < e->qsa_score_net->stage_num; ++st) {
            const int mq = e->qsa_score_net->stages[st].input_shapes[0].dims[0];
            const int gpad = e->qsa_score_net->stages[st].input_shapes[1].dims[0];
            e->qsa_score_configs.emplace_back(mq, gpad);
            if (gpad > e->qsa_score_max_gpad) e->qsa_score_max_gpad = gpad;
          }
          e->qsa_score_is_bf16 = (e->qsa_score_net->input_dtypes[0] == BM_BFLOAT16);
          e->qsa_score_output_is_bf16 = (e->qsa_score_net->output_dtypes[0] == BM_BFLOAT16);
          e->qsa_group_batch_len = grp_blen;
          e->has_batched_qsa = !e->qsa_score_configs.empty();
        }
      }
      std::fprintf(stderr, "[q4f] batched static prefill enabled: max_L=%d stages=%zu split_fa=%d (max_mq=%d max_mk=%d) batched_qsa=%d (grp_N=%d max_G=%d) conv_ch_last=%d\n",
                   e->pf_max_len, e->pf_lens.size(), int(e->has_split_fa), e->pf_fa_max_mq, e->pf_fa_max_mk,
                   int(e->has_batched_qsa), e->qsa_group_batch_len, e->qsa_score_max_gpad, int(e->conv_is_channel_last));
    }
  }
  e->kv_dev_cap = std::max(e->max_stage_win, e->pf_fa_max_mk);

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
    const std::string base_dir = dir_of_path(path);
    const auto ple_path = cv84x6::table_path(base_dir, "ple");
    const auto emb_path = cv84x6::table_path(base_dir);
    const char* env_mode = std::getenv("CV_Q4F_PLE_MEM");
    // Bound W4 host memory on 32 GB boards. BF16 keeps its on-demand mapping.
    const char* fallback = ple_path == base_dir + "/ple_w4.bin" ? "emmc_direct" : "emmc_mmap";
    std::string mode_str = (env_mode && env_mode[0]) ? env_mode : fallback;
    if (mode_str == "host") {
      e->ple_mem_mode = PleMemMode::Host;
    } else if (mode_str == "ion") {
      e->ple_mem_mode = PleMemMode::Ion;
    } else if (mode_str == "emmc_mmap") {
      e->ple_mem_mode = PleMemMode::EmmcMmap;
    } else if (mode_str == "emmc_direct") {
      e->ple_mem_mode = PleMemMode::EmmcDirect;
    } else if (mode_str == "auto") {
      struct stat sp{}, se{};
      uint64_t need_bytes = (::stat(ple_path.c_str(), &sp) == 0 ? uint64_t(sp.st_size) : 0ull) +
                            (::stat(emb_path.c_str(), &se) == 0 ? uint64_t(se.st_size) : 0ull);
      uint64_t avail = cv84x6::host_available_bytes();
      e->ple_mem_mode = (avail >= need_bytes + (4ull << 30)) ? PleMemMode::Host : PleMemMode::Ion;
    } else {
      std::fprintf(stderr,
                   "[q4f] invalid CV_Q4F_PLE_MEM='%s' (expected host|ion|auto|emmc_mmap|emmc_direct)\n",
                   mode_str.c_str());
      return nullptr;
    }
    if (!e->load_ple(ple_path, base_dir, e->ple_mem_mode)) return nullptr;
    const char* embed_mode = e->ple_mem_mode == PleMemMode::Ion ? "ion" : "mmap";
    if (!e->embed.load(emb_path, e->dev, kVocab, kHidden, embed_mode)) {
      std::fprintf(stderr, "[q4f] cannot load embedding table: %s\n", emb_path.c_str());
      return nullptr;
    }
    std::fprintf(stderr,
                 "[q4f] hybrid CPU front-end enabled: ple_mem=%s ple_bytes=%llu embed_bytes=%llu "
                 "cache_rows=%llu (bigram=%llu trigram=%llu) cache_bytes=%llu io=%s align=%zu spec=%d\n",
                 ple_mem_mode_name(e->ple_mem_mode),
                 static_cast<unsigned long long>(e->ple_bytes_loaded),
                 static_cast<unsigned long long>(e->embed.bytes()),
                 static_cast<unsigned long long>(e->ple_row_cache.capacity_rows()),
                 static_cast<unsigned long long>(e->ple_row_cache.bigram_capacity_rows()),
                 static_cast<unsigned long long>(e->ple_row_cache.trigram_capacity_rows()),
                 static_cast<unsigned long long>(e->ple_row_cache.memory_bytes()),
                 e->ple_mem_mode == PleMemMode::EmmcDirect
                     ? (e->fg_ple_io.using_io_uring() ? "io_uring" : "pread")
                     : "mmap",
                 e->ple_mem_mode == PleMemMode::EmmcDirect ? e->fg_ple_io.align_bytes() : size_t(0),
                 int(e->spec_prefetch_enabled));
  }

  // Allocate engine-owned (shared across slots) device working buffers (Tier 3 ION mmap zero-copy)
  bool ok = true;
  ok &= e->alloc_mapped(&e->res_buf[0], &e->res0_vaddr, kResDim * 2, /*cached=*/false);
  ok &= e->alloc(&e->res_buf[1], kResDim * 2);
  if (e->use_shift_stage) {
    for (int b = 0; b < 2; ++b) {
      ok &= e->alloc(&e->shift_qg_buf[b], 8192u * 2u);
      ok &= e->alloc(&e->shift_ainj_buf[b], 4u * 2u);
    }
    ok &= e->alloc_mapped(&e->qsa_tail_cos_buf, &e->qsa_tail_cos_vaddr, 4u * kRopeDim * 4u, /*cached=*/false);
    ok &= e->alloc_mapped(&e->qsa_tail_sin_buf, &e->qsa_tail_sin_vaddr, 4u * kRopeDim * 4u, /*cached=*/false);
  }
  if (e->qsa_kv_gather_net) {
    ok &= e->alloc_mapped(&e->qsa_kv_idx_buf, &e->qsa_kv_idx_vaddr,
                          size_t(FastEngine::kQsaTopGroups + 64) * 4u, /*cached=*/false);
  }
  if (!e->use_shift_stage) {
    for (int j = 0; j < kLinearPerStage; ++j) {
      ok &= e->alloc(&e->rec_backup[j], kRecElems * 2);
    }
  }
  for (int s = 0; s < kNumStages; ++s) {
    ok &= e->alloc_mapped(&e->mixed_one_buf[s], &e->mixed_one_vaddr[s], kHidden * 2, /*cached=*/true);
  }
  ok &= e->alloc_mapped(&e->k_tmp_buf, &e->k_tmp_vaddr, kKvRowBytes, /*cached=*/true);
  ok &= e->alloc_mapped(&e->v_tmp_buf, &e->v_tmp_vaddr, kKvRowBytes, /*cached=*/true);
  for (int i = 0; i < e->shards; ++i) {
    ok &= e->alloc(&e->lm_out_buf[i], e->lm_chunk * 2);
  }
  ok &= e->alloc_mapped(&e->lm_am_val_dev, &e->lm_am_val_vaddr, 64, /*cached=*/true);
  ok &= e->alloc_mapped(&e->lm_am_idx_dev, &e->lm_am_idx_vaddr, 64, /*cached=*/true);

  // Prefill batch buffers (WC mmap for zero-copy CPU-write-only inputs; pf_ple_buf is double-buffered)
  e->pf_cap = 256;
  const int pf_res_rows = std::max(e->pf_cap + 8, e->pf_max_len);
  ok &= e->alloc_mapped(&e->pf_res_buf, &e->pf_res_vaddr, size_t(pf_res_rows) * kResDim * 2, /*cached=*/false);
  ok &= e->alloc_mapped(&e->pf_ple_buf[0], &e->pf_ple_vaddr[0], size_t(pf_res_rows) * kHidden * 2, /*cached=*/false);
  ok &= e->alloc_mapped(&e->pf_ple_buf[1], &e->pf_ple_vaddr[1], size_t(pf_res_rows) * kHidden * 2, /*cached=*/false);
  ok &= e->alloc_mapped(&e->pf_cos_buf, &e->pf_cos_vaddr, size_t(e->pf_cap) * kRopeStrideElems * 2, /*cached=*/false);
  ok &= e->alloc_mapped(&e->pf_sin_buf, &e->pf_sin_vaddr, size_t(e->pf_cap) * kRopeStrideElems * 2, /*cached=*/false);
  ok &= e->alloc_mapped(&e->pf_mask_buf, &e->pf_mask_vaddr, size_t(e->pf_cap) * kMaskStrideElems * 2, /*cached=*/false);
  // Reuse is specific to the split, shifted direct-view graph ABI. The
  // original volume keeps independent allocations and unchanged lifetimes.
  const bool share_pf = e->use_decoupled_pf && e->exp_direct && e->use_batched_prefill;
  if (e->use_batched_prefill) {
    ok &= e->alloc(&e->pf_res_buf2, size_t(e->pf_max_len) * kResDim * 2);
    // Shared L1 PLE history scratch ((9 + pf_max_len) rows) so per-slot ple_hist_buf stays 320 KiB!
    const size_t ple_scratch_bytes = size_t(kPleHistCols + e->pf_max_len) * kResDim * 2u;
    ok &= e->alloc(&e->pf_ple_hist_scratch[0], ple_scratch_bytes);
    // Only the padded last-block fixup uses bank 1. Reserve space for
    // the same static tail selected by launch_pf_lin_layer, including the
    // implicit Concat extension beyond the nine input rows.
    const int tail = share_pf ? e->pick_pf_tail_len(16) : e->pf_max_len;
    const int rows = tail > 0 ? tail : e->pf_max_len;
    ok &= e->alloc(&e->pf_ple_hist_scratch[1], size_t(kPleHistCols + rows) * kResDim * 2);
    ok &= e->alloc_mapped(&e->pf_cos_packed_buf, &e->pf_cos_packed_vaddr, size_t(e->pf_max_len) * kRopeDim * 2, /*cached=*/false);
    ok &= e->alloc_mapped(&e->pf_sin_packed_buf, &e->pf_sin_packed_vaddr, size_t(e->pf_max_len) * kRopeDim * 2, /*cached=*/false);

    // Static GDN C=64 constant matrices uploaded once at open (including 6 block-recursive masks)
    const bool gdn_is_f32 = e->use_decoupled_pf
                                ? (e->pf_gdn_net->input_dtypes[6] == BM_FLOAT32)
                                : (e->pf_layer_net[0]->input_dtypes[3] == BM_FLOAT32);
    const size_t gdn_elem = gdn_is_f32 ? 4u : 2u;
    const size_t gdn_bytes = 64u * 64u * gdn_elem;
    const size_t bm_bytes = 6u * gdn_bytes;
    ok &= e->alloc(&e->pf_gdn_tril_t, gdn_bytes);
    ok &= e->alloc(&e->pf_gdn_tril_inc, gdn_bytes);
    ok &= e->alloc(&e->pf_gdn_block_masks, bm_bytes);
    ok &= e->alloc(&e->pf_gdn_eye, gdn_bytes);
    if (ok) {
      auto upload_mat64 = [&](bm_device_mem_t& dst, auto pred) -> bool {
        if (gdn_is_f32) {
          std::vector<float> buf(64 * 64, 0.0f);
          for (int r = 0; r < 64; ++r)
            for (int c = 0; c < 64; ++c) buf[r * 64 + c] = pred(r, c) ? 1.0f : 0.0f;
          return bm_memcpy_s2d_partial(e->dev, dst, buf.data(), static_cast<unsigned int>(gdn_bytes)) == BM_SUCCESS;
        }
        const uint16_t one = f32_to_bf16(1.0f);
        const uint16_t zero = f32_to_bf16(0.0f);
        std::vector<uint16_t> buf(64 * 64, zero);
        for (int r = 0; r < 64; ++r)
          for (int c = 0; c < 64; ++c) buf[r * 64 + c] = pred(r, c) ? one : zero;
        return bm_memcpy_s2d_partial(e->dev, dst, buf.data(), static_cast<unsigned int>(gdn_bytes)) == BM_SUCCESS;
      };
      ok &= upload_mat64(e->pf_gdn_tril_t, [](int r, int c) { return r <= c; });
      ok &= upload_mat64(e->pf_gdn_tril_inc, [](int r, int c) { return r >= c; });
      ok &= upload_mat64(e->pf_gdn_eye, [](int r, int c) { return r == c; });
      if (gdn_is_f32) {
        std::vector<float> bm(6 * 64 * 64, 0.0f);
        for (int s = 0; s < 6; ++s)
          for (int r = 0; r < 64; ++r)
            for (int c = 0; c < 64; ++c)
              if (((r >> (s + 1)) == (c >> (s + 1))) && (((r >> s) & 1) == 1) && (((c >> s) & 1) == 0))
                bm[(s * 64 + r) * 64 + c] = 1.0f;
        ok &= (bm_memcpy_s2d_partial(e->dev, e->pf_gdn_block_masks, bm.data(), static_cast<unsigned int>(bm_bytes)) == BM_SUCCESS);
      } else {
        const uint16_t one = f32_to_bf16(1.0f);
        const uint16_t zero = f32_to_bf16(0.0f);
        std::vector<uint16_t> bm(6 * 64 * 64, zero);
        for (int s = 0; s < 6; ++s)
          for (int r = 0; r < 64; ++r)
            for (int c = 0; c < 64; ++c)
              if (((r >> (s + 1)) == (c >> (s + 1))) && (((r >> s) & 1) == 1) && (((c >> s) & 1) == 0))
                bm[(s * 64 + r) * 64 + c] = one;
        ok &= (bm_memcpy_s2d_partial(e->dev, e->pf_gdn_block_masks, bm.data(), static_cast<unsigned int>(bm_bytes)) == BM_SUCCESS);
      }
    }
    // Optional small-C GDN constants (C=4, C=16) for small-L batched tail chunks
    auto upload_small_gdn = [&](int C, FastEngine::GdnSmallConsts& dst) -> bool {
      int n_steps = 0;
      for (int t = C; t > 1; t >>= 1) ++n_steps;
      const size_t mb = size_t(C) * size_t(C) * gdn_elem;
      const size_t bmb = size_t(n_steps) * mb;
      dst.C = C;
      bool loc_ok = e->alloc(&dst.tril_t, mb) && e->alloc(&dst.tril_inc, mb) &&
                    e->alloc(&dst.block_masks, bmb) && e->alloc(&dst.eye, mb);
      if (!loc_ok) return false;
      auto up = [&](bm_device_mem_t& m, auto pred) -> bool {
        if (gdn_is_f32) {
          std::vector<float> buf(size_t(C) * size_t(C), 0.0f);
          for (int r = 0; r < C; ++r)
            for (int c = 0; c < C; ++c) buf[size_t(r * C + c)] = pred(r, c) ? 1.0f : 0.0f;
          return bm_memcpy_s2d_partial(e->dev, m, buf.data(), static_cast<unsigned int>(mb)) == BM_SUCCESS;
        }
        const uint16_t one = f32_to_bf16(1.0f), zero = f32_to_bf16(0.0f);
        std::vector<uint16_t> buf(size_t(C) * size_t(C), zero);
        for (int r = 0; r < C; ++r)
          for (int c = 0; c < C; ++c) buf[size_t(r * C + c)] = pred(r, c) ? one : zero;
        return bm_memcpy_s2d_partial(e->dev, m, buf.data(), static_cast<unsigned int>(mb)) == BM_SUCCESS;
      };
      loc_ok &= up(dst.tril_t, [](int r, int c) { return r <= c; });
      loc_ok &= up(dst.tril_inc, [](int r, int c) { return r >= c; });
      loc_ok &= up(dst.eye, [](int r, int c) { return r == c; });
      if (gdn_is_f32) {
        std::vector<float> bm(size_t(n_steps) * size_t(C) * size_t(C), 0.0f);
        for (int s = 0; s < n_steps; ++s)
          for (int r = 0; r < C; ++r)
            for (int c = 0; c < C; ++c)
              if (((r >> (s + 1)) == (c >> (s + 1))) && (((r >> s) & 1) == 1) && (((c >> s) & 1) == 0))
                bm[size_t((s * C + r) * C + c)] = 1.0f;
        loc_ok &= (bm_memcpy_s2d_partial(e->dev, dst.block_masks, bm.data(), static_cast<unsigned int>(bmb)) == BM_SUCCESS);
      } else {
        const uint16_t one = f32_to_bf16(1.0f), zero = f32_to_bf16(0.0f);
        std::vector<uint16_t> bm(size_t(n_steps) * size_t(C) * size_t(C), zero);
        for (int s = 0; s < n_steps; ++s)
          for (int r = 0; r < C; ++r)
            for (int c = 0; c < C; ++c)
              if (((r >> (s + 1)) == (c >> (s + 1))) && (((r >> s) & 1) == 1) && (((c >> s) & 1) == 0))
                bm[size_t((s * C + r) * C + c)] = one;
        loc_ok &= (bm_memcpy_s2d_partial(e->dev, dst.block_masks, bm.data(), static_cast<unsigned int>(bmb)) == BM_SUCCESS);
      }
      return loc_ok;
    };
    if (ok && e->use_decoupled_pf) {
      for (int st = 0; ok && st < e->pf_gdn_net->stage_num; ++st) {
        const int gC = e->pf_gdn_net->stages[st].input_shapes[6].dims[0];
        if (gC == 4 && e->pf_gdn_c4.C == 0) ok &= upload_small_gdn(4, e->pf_gdn_c4);
        else if (gC == 16 && e->pf_gdn_c16.C == 0) ok &= upload_small_gdn(16, e->pf_gdn_c16);
      }
    }

    // Static causal [128, 128] template mask for legacy monolithic cold FAttention (mask_size=128)
    if (!e->use_decoupled_pf) {
      const bool m128_is_f32 = (e->pf_layer_net[3]->input_dtypes[3] == BM_FLOAT32);
      const size_t m128_bytes = 128u * 128u * (m128_is_f32 ? 4u : 2u);
      ok &= e->alloc(&e->pf_causal_mask128, m128_bytes);
      if (ok) {
        if (m128_is_f32) {
          std::vector<float> buf(128 * 128);
          for (int r = 0; r < 128; ++r)
            for (int c = 0; c < 128; ++c) buf[r * 128 + c] = (c <= r) ? 0.0f : -1.0e9f;
          ok &= (bm_memcpy_s2d_partial(e->dev, e->pf_causal_mask128, buf.data(), static_cast<unsigned int>(m128_bytes)) == BM_SUCCESS);
        } else {
          const uint16_t z = f32_to_bf16(0.0f);
          const uint16_t n = f32_to_bf16(-10000.0f);
          std::vector<uint16_t> buf(128 * 128);
          for (int r = 0; r < 128; ++r)
            for (int c = 0; c < 128; ++c) buf[r * 128 + c] = (c <= r) ? z : n;
          ok &= (bm_memcpy_s2d_partial(e->dev, e->pf_causal_mask128, buf.data(), static_cast<unsigned int>(m128_bytes)) == BM_SUCCESS);
        }
      }
    }
    if (e->use_decoupled_pf) {
      const size_t maxL = size_t(e->pf_max_len);
      const size_t maxB = size_t(e->pf_moe_max_len);
      if (share_pf) {
        // The CPU stages the nine history rows in the prefix only. Its
        // extension is written by pre and dead before mid writes the HC
        // residual. All device accesses run on the same ordered queue.
        // The independent tail bank above protects that residual until add.
        e->pf_res_shared_buf = view_mem(e->pf_ple_hist_scratch[0], size_t(kPleHistCols) * kResDim * 2,
                                       maxL * kResDim * 2);
      } else {
        ok &= e->alloc(&e->pf_res_shared_buf, maxL * kResDim * 2);
      }
      ok &= e->alloc(&e->pf_gdn_q_buf, maxL * 16 * 128 * 2);
      ok &= e->alloc(&e->pf_gdn_k_buf, maxL * 16 * 128 * 2);
      ok &= e->alloc(&e->pf_gdn_v_buf, maxL * 32 * 128 * 2);
      ok &= e->alloc(&e->pf_gdn_g_buf, maxL * 32 * 2);
      ok &= e->alloc(&e->pf_gdn_beta_buf, maxL * 32 * 2);
      ok &= e->alloc(&e->pf_gdn_core_buf, maxL * 32 * 128 * 2);
      ok &= e->alloc_mapped(&e->pf_mm_buf, &e->pf_mm_vaddr, maxL * kHidden * 2, /*cached=*/true);
      ok &= e->alloc(&e->pf_minj_buf, maxL * 4 * 2);
      ok &= e->alloc_mapped(&e->pf_tk_idx_buf, &e->pf_tk_idx_vaddr, maxL * 8 * 4, /*cached=*/true);
      ok &= e->alloc_mapped(&e->pf_tk_w_buf, &e->pf_tk_w_vaddr, maxL * 8 * 4, /*cached=*/true);
      // Write-only CPU->TPU buffers (pf_exp_x_buf & pf_moe_acc_buf) default to WC mmap (zero RFO & zero flush ioctl);
      // set CV_Q4F_EXP_X_CACHED=1 / CV_Q4F_MOE_ACC_CACHED=1 (or *_WC=0) to force Cached mmap for A/B.
      const char* exp_wc_env = std::getenv("CV_Q4F_EXP_X_WC");
      const char* exp_ca_env = std::getenv("CV_Q4F_EXP_X_CACHED");
      e->exp_x_cached = (exp_ca_env && std::strcmp(exp_ca_env, "1") == 0) ||
                        (exp_wc_env && std::strcmp(exp_wc_env, "0") == 0);
      const char* acc_wc_env = std::getenv("CV_Q4F_MOE_ACC_WC");
      const char* acc_ca_env = std::getenv("CV_Q4F_MOE_ACC_CACHED");
      e->moe_acc_cached = (acc_ca_env && std::strcmp(acc_ca_env, "1") == 0) ||
                          (acc_wc_env && std::strcmp(acc_wc_env, "0") == 0);
      const char* sync_l_env = std::getenv("CV_Q4F_MOE_SYNC_LAUNCH");
      e->moe_async_launch = !(sync_l_env && std::strcmp(sync_l_env, "1") == 0);
      if (e->exp_direct && e->tpu_row_gather_mode == 2 && !e->pf_row_gather_lens.empty() &&
          e->pf_row_gather_lens.back() >= 8192) {
        e->exp_bank_rows = 8192;
      }
      const char* bank_env = std::getenv("CV_Q4F_EXP_BANK_ROWS");
      if (bank_env && bank_env[0]) {
        const int br = std::atoi(bank_env);
        if (br >= 2048 && br <= 8192) e->exp_bank_rows = br;
      }
      const char* mt_env = std::getenv("CV_Q4F_MOE_THREADS");
      if (mt_env && mt_env[0]) {
        const int mt = std::atoi(mt_env);
        if (mt >= 1 && mt <= FastEngine::FastPool::kMaxThreads) e->moe_pool_threads = mt;
      }
      ok &= e->alloc_mapped(&e->pf_moe_acc_buf, &e->pf_moe_acc_vaddr, maxL * kHidden * 2, /*cached=*/e->moe_acc_cached);
      if (ok) {
        // Zero-init once at open so skipped padding rows [valid_L .. pad_L) are strictly finite BF16 (never NaN/Inf).
        std::memset(e->pf_moe_acc_vaddr, 0, maxL * kHidden * 2);
        if (e->moe_acc_cached) {
          ok &= e->flush_cached(e->pf_moe_acc_buf, maxL * kHidden * 2);
        } else {
          cpu_dsb_sy();
        }
        std::vector<uint8_t> z_core(maxL * 32 * 128 * 2, 0);
        ok &= (bm_memcpy_s2d_partial(e->dev, e->pf_gdn_core_buf, z_core.data(),
                                     static_cast<unsigned int>(z_core.size())) == BM_SUCCESS);
      }
      if (e->use_expert_mlp_moe) {
        const size_t bank_bytes = size_t(e->exp_bank_rows) * kHidden * 2;
        for (int bk = 0; bk < 2; ++bk) {
          ok &= e->alloc_mapped(&e->pf_exp_x_buf[bk], &e->pf_exp_x_vaddr[bk], bank_bytes, /*cached=*/e->exp_x_cached);
          ok &= e->alloc_mapped(&e->pf_exp_y_buf[bk], &e->pf_exp_y_vaddr[bk], bank_bytes, /*cached=*/true);
          if (e->pf_row_gather_net && !e->pf_row_gather_lens.empty()) {
            const size_t idx_b = size_t(std::max(e->exp_bank_rows, e->pf_row_gather_lens.back())) * 4u;
            ok &= e->alloc_mapped(&e->pf_row_gather_idx_buf[bk], &e->pf_row_gather_idx_vaddr[bk], idx_b, /*cached=*/false);
          }
          if (ok) {
            std::memset(e->pf_exp_x_vaddr[bk], 0, bank_bytes);
            if (e->exp_x_cached) ok &= e->flush_cached(e->pf_exp_x_buf[bk], bank_bytes);
          }
        }
        if (ok) {
          if (!e->exp_x_cached) cpu_dsb_sy();
          e->pf_moe_acc_f32.assign(maxL * kHidden, 0.0f);
          e->routing.reserve(maxL, size_t(e->exp_bank_rows));
          if (e->moe_async_launch) e->moe_launcher.init();
        }
      } else {
        for (int bk = 0; bk < 2; ++bk) {
          ok &= e->alloc_mapped(&e->pf_moe_mm_bin[bk], &e->pf_moe_mm_bin_vaddr[bk], maxB * kHidden * 2, /*cached=*/false);
          ok &= e->alloc_mapped(&e->pf_moe_idx_bin[bk], &e->pf_moe_idx_bin_vaddr[bk], maxB * 8 * 4, /*cached=*/false);
          ok &= e->alloc_mapped(&e->pf_moe_w_bin[bk], &e->pf_moe_w_bin_vaddr[bk], maxB * 8 * 2, /*cached=*/false);
          ok &= e->alloc_mapped(&e->pf_moe_out_bin[bk], &e->pf_moe_out_bin_vaddr[bk], maxB * kHidden * 2, /*cached=*/true);
        }
      }
    }

    if (e->has_split_fa) {
      // Full-attention Q and linear-attention V are both 4096 BF16s per
      // row. Each pre graph overwrites all L rows before the next read.
      if (share_pf)
        e->pf_q_buf = e->pf_gdn_v_buf;
      else
        ok &= e->alloc(&e->pf_q_buf, size_t(e->pf_max_len) * 4096 * 2);
      ok &= e->alloc(&e->pf_gate_buf, size_t(e->pf_max_len) * 4096 * 2);
      ok &= e->alloc(&e->pf_ainj_buf, size_t(e->pf_max_len) * 4 * 2);
      ok &= e->alloc(&e->pf_fa_out_buf, size_t(e->pf_max_len) * 4096 * 2);
      if (ok) {
        std::vector<uint8_t> z_fa(size_t(e->pf_max_len) * 4096 * 2, 0);
        ok &= (bm_memcpy_s2d_partial(e->dev, e->pf_fa_out_buf, z_fa.data(),
                                     static_cast<unsigned int>(z_fa.size())) == BM_SUCCESS);
      }
      const size_t fa_mask_elem = (e->pf_fa_net->input_dtypes[3] == BM_FLOAT32) ? 4u : 2u;
      e->pf_fa_mask_stride = align_4k(size_t(e->pf_fa_max_mq) * e->pf_fa_max_mk * fa_mask_elem);
      e->pf_fa_mask_slots = 4;
      ok &= e->alloc_mapped(&e->pf_fa_mask_buf, &e->pf_fa_mask_vaddr,
                            e->pf_fa_mask_stride * size_t(e->pf_fa_mask_slots), /*cached=*/false);
    }
    if (e->has_batched_qsa || e->use_decoupled_pf) {
      ok &= e->alloc_mapped(&e->pf_mixed_tmp_buf, &e->pf_mixed_tmp_vaddr, size_t(e->pf_max_len) * kHidden * 2, /*cached=*/true);
      ok &= e->alloc_mapped(&e->pf_k_tmp_buf, &e->pf_k_tmp_vaddr, size_t(e->pf_max_len) * kKvRowBytes, /*cached=*/true);
      ok &= e->alloc_mapped(&e->pf_v_tmp_buf, &e->pf_v_tmp_vaddr, size_t(e->pf_max_len) * kKvRowBytes, /*cached=*/true);
    }
    if (e->has_batched_qsa) {
      const int g_bn = e->qsa_group_batch_len;
      for (int bk = 0; bk < 2; ++bk) {
        ok &= e->alloc_mapped(&e->pf_qsa_h_buf[bk], &e->pf_qsa_h_vaddr[bk], size_t(g_bn) * kHidden * 4, /*cached=*/false);
        ok &= e->alloc_mapped(&e->pf_qsa_cos_buf[bk], &e->pf_qsa_cos_vaddr[bk], size_t(g_bn) * kRopeDim * 4, /*cached=*/false);
        ok &= e->alloc_mapped(&e->pf_qsa_sin_buf[bk], &e->pf_qsa_sin_vaddr[bk], size_t(g_bn) * kRopeDim * 4, /*cached=*/false);
        ok &= e->alloc_mapped(&e->pf_qsa_k_buf[bk], &e->pf_qsa_k_vaddr[bk], size_t(g_bn / kQsaGroup) * 128 * 4, /*cached=*/true);
      }
      ok &= e->alloc(&e->pf_qsa_q_buf, size_t(g_bn) * 4 * 128 * 4);
      ok &= e->alloc_mapped(&e->pf_qsa_scores_buf, &e->pf_qsa_scores_vaddr, size_t(e->qsa_score_max_gpad) * 4, /*cached=*/true);
    }
  }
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

  if (!ok) return nullptr;
  // Initialize shared 8-core FastPool before scale packing & slot init
  e->pool4.init();
  if (!e->init_packed_expert_scales()) return nullptr;
  // Allocate permanent default SessionSlot 0 and activate it (O10 multi-slot ready)
  {
    std::unique_ptr<FastEngine::SessionSlot> slot0(new (std::nothrow) FastEngine::SessionSlot);
    if (!slot0 || !e->alloc_slot(*slot0)) return nullptr;
    e->slots.emplace(0, std::move(slot0));
    e->swap_slot_with_active(*e->slots[0]);
    e->active_slot_id = 0;
  }
  if (!e->init_batch(net_names) || !e->reset()) return nullptr;
  // Warm up TPU instruction/kernel caches once at load time so the first user request has zero cold-kernel penalty.
  {
    int dummy_tok = 0;
    if (!e->decode_one_fast(e->eos_id, &dummy_tok, nullptr) || !e->reset()) {
      return nullptr;
    }
    e->reset_ple_stats();
  }
  // Launch non-blocking background sequential hot-cache warmup after open completes (1B)
  e->start_warmup_thread_if_present();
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
  return e && e->flush_batch() && e->reset();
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
  return e && e->flush_batch() && e->append(token_ids, count, patches, image_embeds, num_image_embeds,
                        out_next_token, out_logits_opt);
}

size_t cv_q4f_snapshot_size(void* handle) {
  auto* e = static_cast<FastEngine*>(handle);
  return e ? e->snapshot_bytes() : 0;
}

bool cv_q4f_snapshot_save(void* handle, uint8_t* dst, size_t max_bytes, size_t* out_bytes) {
  auto* e = static_cast<FastEngine*>(handle);
  return e && e->flush_batch() && e->save_snapshot(dst, max_bytes, out_bytes);
}

bool cv_q4f_snapshot_restore(void* handle, const uint8_t* src, size_t bytes) {
  auto* e = static_cast<FastEngine*>(handle);
  return e && e->flush_batch() && e->restore_snapshot(src, bytes);
}

void cv_q4f_ple_stats(void* handle, CvQ4fPleStats* out_stats) {
  auto* e = static_cast<FastEngine*>(handle);
  if (!out_stats) return;
  if (!e) {
    *out_stats = CvQ4fPleStats{};
    return;
  }
  *out_stats = e->ple_stats;
  out_stats->cache_capacity_rows = e->ple_row_cache.capacity_rows();
  out_stats->cache_used_rows = e->ple_row_cache.used_rows();
  out_stats->cache_bytes = e->ple_row_cache.memory_bytes();
  out_stats->io_uring_active =
      (e->ple_mem_mode == PleMemMode::EmmcDirect && e->fg_ple_io.using_io_uring()) ? 1u : 0u;
  out_stats->direct_align_bytes =
      (e->ple_mem_mode == PleMemMode::EmmcDirect) ? e->fg_ple_io.align_bytes() : 0u;
  out_stats->warmup_loaded_rows = e->warmup_loaded_rows.load(std::memory_order_acquire);
  out_stats->warmup_done = e->warmup_done.load(std::memory_order_acquire) ? 1u : 0u;
  out_stats->spec_prefetch_rows = e->spec_prefetch_rows_atomic.load(std::memory_order_relaxed);
  out_stats->spec_budget_cutoffs = e->spec_budget_cutoffs_atomic.load(std::memory_order_relaxed);
  out_stats->pread_calls += e->spec_bg_calls_atomic.load(std::memory_order_relaxed);
  out_stats->pread_bytes += e->spec_bg_bytes_atomic.load(std::memory_order_relaxed);
}

void cv_q4f_ple_stats_reset(void* handle) {
  auto* e = static_cast<FastEngine*>(handle);
  if (e) e->reset_ple_stats();
}

bool cv_q4f_ple_save_hot_cache(void* handle, const char* path_opt) {
  auto* e = static_cast<FastEngine*>(handle);
  if (!e || e->ple_mem_mode != PleMemMode::EmmcDirect || !e->ple_row_cache.enabled()) return false;
  std::string dst = (path_opt && path_opt[0]) ? std::string(path_opt) : e->hot_cache_path;
  if (dst.empty()) return false;
  return e->ple_row_cache.save_hot_snapshot(dst, e->ple_hdr, e->ple_bytes_loaded, e->hot_cache_save_max_bytes);
}

bool cv_q4f_ple_wait_warmup(void* handle, int timeout_ms) {
  auto* e = static_cast<FastEngine*>(handle);
  return e && e->wait_warmup(timeout_ms);
}

bool cv_q4f_supports_batch(void* handle) {
  auto* e = static_cast<FastEngine*>(handle);
  return e && e->cb.enabled;
}

int cv_q4f_batch_limit(void* handle) {
  auto* e = static_cast<FastEngine*>(handle);
  return e && e->cb.enabled ? e->cb.limit : 0;
}

bool cv_q4f_step_batch(void* handle, int count, const int* slots, const int32_t* tokens, int* result) {
  auto* e = static_cast<FastEngine*>(handle);
  if (!e) return false;
  if (e->step_batch(count, slots, tokens, result)) return true;
  if (e->cb.enabled) e->sync_dev();
  return false;
}

int cv_q4f_session_create(void* handle) {
  auto* e = static_cast<FastEngine*>(handle);
  return e ? e->create_session() : -1;
}

bool cv_q4f_session_destroy(void* handle, int slot_id) {
  auto* e = static_cast<FastEngine*>(handle);
  return e && e->release_session(slot_id);
}

bool cv_q4f_session_select(void* handle, int slot_id) {
  auto* e = static_cast<FastEngine*>(handle);
  return e && e->select_session(slot_id);
}

size_t cv_q4f_session_state_bytes(void* handle) {
  auto* e = static_cast<FastEngine*>(handle);
  return e ? e->slot_base_ion_bytes() : 0u;
}

size_t cv_q4f_kv_bytes_per_token(void* handle) {
  auto* e = static_cast<FastEngine*>(handle);
  return e ? e->kv_bytes_per_token() : 0u;
}

size_t cv_q4f_linear_state_bytes(void* handle) {
  auto* e = static_cast<FastEngine*>(handle);
  return e ? e->linear_state_bytes() : 0u;
}

}  // extern "C"
