// Standalone O_DIRECT test using the engine's actual backend. From the repository root:
// sed -n '/^class PleDirectPool {/,/^struct FastEngine {/{ /^struct FastEngine {/!p; }' native/src/qwen4_fast_engine.cpp > ple_io.inc
// g++ -I. -Inative/include -std=c++17 -O2 -pthread tools/qwen4/ple_io.cpp -o ple_io
// ./ple_io ple_w4.bin < ids.txt     # whitespace-separated token IDs
#include <errno.h>
#include <fcntl.h>
#include <linux/io_uring.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <iostream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <unordered_map>
#include <vector>

#include "qwen4_cpu_ops.hpp"

namespace {
constexpr size_t kPageSize = 4096;
#include "ple_io.inc"

void require(bool ok) {
  if (!ok) throw std::runtime_error("PLE lookup failed");
}
}  // namespace

int main(int argc, char** argv) {
  using namespace cv84x6::q4cpu;
  if (argc != 2) return 2;
  int fd = open(argv[1], O_RDONLY);
  struct stat st{};
  PleW4Header header{};
  require(fd >= 0 && fstat(fd, &st) == 0 && pread(fd, &header, sizeof(header), 0) == sizeof(header) &&
          validate_ple_header(header, st.st_size));
  close(fd);
  std::vector<uint32_t> rows;
  std::unordered_map<uint32_t, size_t> index;
  int token = 0, prev = header.eos_id, older = prev;
  int tokens = 0;
  while (std::cin >> token) {
    require(token >= 0 && uint32_t(token) < header.vocab_size && ++tokens <= 2048);
    uint32_t keys[kPleMaxHeads];
    ple_hash_window(header, token, prev, older, keys);
    for (uint32_t j = 0; j < header.num_heads; ++j) {
      uint32_t i = header.head_offsets[j] + keys[j];
      if (index.emplace(i, rows.size()).second) rows.push_back(i);
    }
    older = prev;
    prev = token;
  }
  require(!rows.empty());
  std::vector<uint32_t> ordered = rows;
  std::sort(ordered.begin(), ordered.end());
  const size_t stride = header.row_stride;
  std::vector<uint8_t> ref(rows.size() * stride), data(ref.size());
  struct Test {
    int threads;
    size_t align;
    bool sort;
  };
  std::vector<Test> configs = {{0, 512, true}, {0, 512, false}, {0, 4096, true},
                               {1, 512, true}, {4, 512, true},  {8, 512, true}};
  for (int trial = 0; trial < 3; ++trial) {
    for (const auto& cfg : configs) {
      const auto& seq = cfg.sort ? ordered : rows;
      PleIoBackend io;
      require(io.open(argv[1], st.st_size, header.data_offset, stride, std::max(cfg.threads, 1), cfg.align,
                      cfg.threads ? "pool" : "io_uring"));
      uint64_t calls = 0, bytes = 0;
      auto t = std::chrono::steady_clock::now();
      require(io.read_batch(seq.data(), data.data(), seq.size(), &calls, &bytes));
      double sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t).count();
      for (size_t i = 0; i < seq.size(); ++i) {
        auto* dst = ref.data() + index.at(seq[i]) * stride;
        auto* src = data.data() + i * stride;
        if (trial == 0 && &cfg == configs.data())
          std::memcpy(dst, src, stride);
        else
          require(!std::memcmp(dst, src, stride));
      }
      std::printf(
          "io trial=%d tokens=%d rows=%zu ring=%d threads=%d align=%zu sorted=%d calls=%llu bytes=%llu "
          "ms=%.3f iops=%.1f\n",
          trial, tokens, rows.size(), int(io.using_io_uring()), io.num_threads(), io.align_bytes(),
          int(cfg.sort), (unsigned long long)calls, (unsigned long long)bytes, sec * 1000, calls / sec);
    }
    std::reverse(configs.begin(), configs.end());
  }
}
