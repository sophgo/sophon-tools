#pragma once
// Shared CV84X6 dynamic-ViT safety guardrails for Qwen3.6 MoE, Qwen3.8, and Qwen3.5 engines.
//
// Addresses MYS-3510 failure modes proven across firmware/driver/runtime:
// 1. C906 map_to_kaddr() DDR mapping ceiling (bmcpu app/cv84x6_drv/cv84x6_drv.c:427,598):
//    C906 maps only [0x1000000000, 0x1800000000) (32 GiB). On 64 GB boards with a 30 GiB
//    NPU ION heap [0x1090000000, 0x1810000000), the top 256 MiB [0x1800000000, 0x1810000000)
//    returns NULL from map_to_kaddr(), causing instant SIGSEGV (0xAA0B0036) inside
//    sg_api_dynamic_fullnet (ir_mem / output_shape_addr).
// 2. Silent timeout swallow in tpu-runtime Bmruntime::launch_ir() (bmruntime.cpp:875) +
//    bmdrv_thread_sync_api() (bm_api.c:1578): when sg_api_dynamic_fullnet crashes or times out
//    (-ETIMEDOUT), bmrt_launch_tensor_ex() and bm_thread_sync() both return success, allowing
//    follow-on static launches to pile up to 16 consecutive timeouts and degrade the mailbox.
//    We detect this deterministically via:
//      - Pre-launch 64-byte BF16 sentinel (0x7FC1) in vit_out, verified overwritten post-launch;
//      - Output tensor shape sanity check;
//      - Pre/post /proc/bmtpu/mbox_info inspection for fails delta, degraded=1, or C906 signal
//        crash flags (0xAAxx00xx where signal byte != 0x55, e.g., 0xAA0B0036 = SIGSEGV).

#include "bmlib_runtime.h"
#include "bmruntime_interface.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>

namespace cv84x6_vit {

constexpr uint64_t kC906MappedDdrBase = 0x1000000000ULL;
constexpr uint64_t kC906MappedDdrEnd  = 0x1800000000ULL;  // 32 GiB window mapped by bmcpu
constexpr uint16_t kVitOutSentinelU16 = 0x7FC1u;          // Distinct BF16 quiet-NaN sentinel
constexpr size_t kVitOutSentinelElems = 32u;              // 64 bytes (1 cache line)

// Returns true iff [addr, addr + size) does not enter C906's unmapped DDR region >= 0x1800000000.
// Low synthetic addresses (< 0x1000000000, e.g., host fake_bm test heap) are always permitted.
inline bool addr_in_c906_mapped_ddr(uint64_t addr, uint64_t size) {
  if (addr < kC906MappedDdrBase) return true;
  if (addr >= kC906MappedDdrEnd) return false;
  return size <= (kC906MappedDdrEnd - addr);
}

// Probe whether a transient 4 KiB ION allocation (such as Bmruntime::launch_ir()'s
// output_shape_mem) would stay below C906's 0x1800000000 map_to_kaddr() ceiling.
inline bool probe_c906_mapped_ddr_headroom(bm_handle_t dev, uint64_t* out_addr = nullptr) {
  bm_device_mem_t probe{};
  if (bm_malloc_device_byte(dev, &probe, 4096u) != BM_SUCCESS) {
    if (out_addr) *out_addr = 0;
    return false;
  }
  const uint64_t addr = static_cast<uint64_t>(probe.u.device.device_addr);
  const uint64_t sz = static_cast<uint64_t>(probe.size);
  bm_free_device(dev, probe);
  if (out_addr) *out_addr = addr;
  return addr_in_c906_mapped_ddr(addr, sz);
}

struct MboxHealth {
  bool available = false;
  bool degraded = false;
  uint64_t fails = 0;
  uint32_t crashed_core_mask = 0;     // bit i set if core i running_flag indicates signal crash
  uint32_t core_running[8]{};
  int core_count = 0;
};

// True iff a C906 shared_scaler_info running_flag indicates bm_sighandler() caught a fatal signal.
// Normal running_flag has upper 16 bits == 0xAA55; bm_sighandler() overwrites byte 2 with sig
// (e.g., 0xAA0B0036 for SIGSEGV=11, 0xAA07xxxx for SIGBUS=7).
inline bool is_c906_crash_flag(uint32_t running_flag) {
  const uint32_t magic = (running_flag >> 24) & 0xFFu;
  const uint32_t sig = (running_flag >> 16) & 0xFFu;
  return (magic == 0xAAu) && (sig != 0x55u) && (sig != 0x00u);
}

inline MboxHealth parse_mbox_info_text(const std::string& text) {
  MboxHealth h{};
  if (text.empty()) return h;
  h.available = true;

  auto find_u64 = [&](const std::string& line, const char* key, uint64_t* out) -> bool {
    const size_t pos = line.find(key);
    if (pos == std::string::npos) return false;
    const char* s = line.c_str() + pos + std::strlen(key);
    char* end = nullptr;
    unsigned long long v = std::strtoull(s, &end, 0);
    if (end == s) return false;
    *out = static_cast<uint64_t>(v);
    return true;
  };

  std::istringstream iss(text);
  std::string line;
  while (std::getline(iss, line)) {
    if (line.find("mbox:") != std::string::npos) {
      uint64_t deg = 0, fl = 0;
      if (find_u64(line, "degraded=", &deg)) h.degraded = (deg != 0);
      if (find_u64(line, "fails=", &fl)) h.fails = fl;
    } else if (line.find("running=") != std::string::npos) {
      uint64_t running = 0;
      if (find_u64(line, "running=", &running)) {
        uint64_t cid = static_cast<uint64_t>(h.core_count);
        find_u64(line, "core_id=", &cid);
        if (cid < 8) {
          h.core_running[cid] = static_cast<uint32_t>(running);
          if (static_cast<int>(cid) + 1 > h.core_count) {
            h.core_count = static_cast<int>(cid) + 1;
          }
          if (is_c906_crash_flag(static_cast<uint32_t>(running))) {
            h.crashed_core_mask |= (1u << cid);
          }
        }
      }
    }
  }
  return h;
}

inline MboxHealth read_mbox_health() {
  const char* env_path = std::getenv("CV_BMTPU_MBOX_INFO_PATH");
  const char* candidates[3] = {
      (env_path && env_path[0]) ? env_path : nullptr,
      "/proc/bmtpu/mbox_info",
      "/proc/bmtpu0/mbox_info",
  };
  for (const char* p : candidates) {
    if (!p) continue;
    std::ifstream ifs(p);
    if (!ifs.is_open()) continue;
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return parse_mbox_info_text(oss.str());
  }
  return MboxHealth{};
}

inline std::string format_mbox_fault(const char* stage, const MboxHealth& pre, const MboxHealth& post) {
  char buf[256];
  std::snprintf(buf, sizeof(buf),
                "vit %s mbox fault: degraded=%d fails=%llu->%llu crashed_cores=0x%x",
                stage, post.degraded ? 1 : 0,
                static_cast<unsigned long long>(pre.fails),
                static_cast<unsigned long long>(post.fails),
                post.crashed_core_mask);
  std::string msg(buf);
  if (post.crashed_core_mask != 0) {
    for (int c = 0; c < post.core_count && c < 8; ++c) {
      if (post.crashed_core_mask & (1u << c)) {
        char cb[48];
        std::snprintf(cb, sizeof(cb), " core%d=0x%08x", c, post.core_running[c]);
        msg += cb;
      }
    }
  }
  return msg;
}

inline bool write_vit_out_sentinel(bm_handle_t dev, bm_device_mem_t vit_out, size_t out_elems) {
  const size_t n = out_elems < kVitOutSentinelElems ? out_elems : kVitOutSentinelElems;
  if (n == 0) return true;
  uint16_t sentinel[kVitOutSentinelElems];
  for (size_t i = 0; i < n; ++i) sentinel[i] = kVitOutSentinelU16;
  return bm_memcpy_s2d_partial(dev, vit_out, sentinel, static_cast<unsigned int>(n * sizeof(uint16_t))) == BM_SUCCESS;
}

// Returns true iff every checked leading element still matches kVitOutSentinelU16,
// proving dynamic vit did not write output (silent timeout / C906 crash swallowed by bmrt).
inline bool is_vit_out_sentinel_untouched(const uint16_t* out_bf16, size_t out_elems) {
  const size_t n = out_elems < kVitOutSentinelElems ? out_elems : kVitOutSentinelElems;
  if (n == 0 || !out_bf16) return false;
  for (size_t i = 0; i < n; ++i) {
    if (out_bf16[i] != kVitOutSentinelU16) return false;
  }
  return true;
}

inline bool is_vit_out_shape_valid(const bm_shape_t& shape, int max_merged, int hidden) {
  if (shape.num_dims != 2) return false;
  if (shape.dims[0] <= 0 || shape.dims[0] > max_merged) return false;
  if (shape.dims[1] != hidden) return false;
  return true;
}

}  // namespace cv84x6_vit
