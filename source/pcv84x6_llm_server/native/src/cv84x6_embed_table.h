#pragma once

#include "cv84x6_emw8.h"
#include "json_lite.h"
#include "qwen4_cpu_ops.hpp"

#include <bmlib_runtime.h>
#include <cerrno>
#include <climits>
#include <cstdlib>
#include <fcntl.h>
#include <fstream>
#include <memory>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace cv84x6 {

// An explicit basename is authoritative. Never mask a broken preferred file
// (including a dangling symlink) by silently changing the model's precision.
inline std::string table_path(const std::string& dir, const std::string& kind = "embed") {
  const std::string manifest = dir + "/model-manifest.json";
  struct stat st{};
  if (::lstat(manifest.c_str(), &st) == 0) {
    std::ifstream in(manifest);
    if (!in) return {};
    std::string text((std::istreambuf_iterator<char>(in)), {});
    json::Value root;
    if (!json::parse(text, &root, nullptr) || !root.is_object()) return {};
    const auto* field = root.get(kind + "_file");
    if (field && !field->is_null()) {
      const auto& name = field->str();
      if (!field->is_string() || name.empty() || name == "." || name == ".." ||
          name.find_first_of("/\\") != std::string::npos || name.find('\0') != std::string::npos) return {};
      return dir + "/" + name;
    }
  } else if (errno != ENOENT) {
    return {};
  }
  const auto path = dir + "/" + kind + "_bf16.bin";
  if (::lstat(path.c_str(), &st) == 0 || errno != ENOENT) return path;
  return dir + (kind == "embed" ? "/embed_w8.bin" : "/ple_w4.bin");
}

inline uint64_t host_available_bytes() {
  std::ifstream in("/proc/meminfo");
  std::string line;
  while (std::getline(in, line)) {
    unsigned long long kb;
    if (std::sscanf(line.c_str(), "MemAvailable: %llu", &kb) == 1) return kb * 1024;
  }
  return 0;
}

// Little-endian EMBF v1: 16 uint32 words (magic, version, vocab, hidden,
// group=0, stride=2*hidden, offset=64, 9 reserved), then raw HF BF16 rows.
class EmbedTable {
 public:
  EmbedTable() = default;
  EmbedTable(const EmbedTable&) = delete;
  EmbedTable& operator=(const EmbedTable&) = delete;
  ~EmbedTable() { close(); }

  // Exact vocab for dense graphs, a bounded unpadded vocab for MoE.
  bool load(const std::string& path, bm_handle_t bm, uint32_t vocab, uint32_t hidden,
            const char* mode, bool padded = false, unsigned reserve_gib = 2) {
    close();
    struct File {
      int fd;
      ~File() { if (fd >= 0) ::close(fd); }
    } f{::open(path.c_str(), O_RDONLY | O_CLOEXEC)};
    struct stat st{};
    if (f.fd < 0 || ::fstat(f.fd, &st) || !S_ISREG(st.st_mode) || st.st_size < 64 ||
        !read_all(f.fd, &header_, sizeof header_, 0)) return false;
    const auto& h = header_;
    const uint64_t bytes = st.st_size;
    if (bytes > SIZE_MAX || !h.vocab_size || h.vocab_size > vocab ||
        (!padded && h.vocab_size != vocab) || !hidden || hidden > INT_MAX || h.hidden_size != hidden ||
        h.version != 1 || h.data_offset < 64 || bytes != h.data_offset + uint64_t(h.row_stride) * h.vocab_size)
      return false;
    if (h.magic == kBf16) {
      if (h.group_size || h.row_stride != uint64_t(hidden) * 2 || h.data_offset != 64) return false;
    } else {
      if ((h.magic != emw8::kEmbedW8Magic && h.magic != q4cpu::kEmbedW8Magic) ||
          h.group_size != 128 || hidden % 128 || h.row_stride != uint64_t(hidden) + hidden / 64) return false;
    }

    const std::string placement = mode ? mode : "mmap";
    const size_t payload = bytes - h.data_offset;
    if (placement == "ion") {
      if (!bm || payload > INT_MAX - 4095u ||
          bm_malloc_device_byte(bm, &ion_, (payload + 4095u) & ~size_t(4095)) != BM_SUCCESS) return false;
      bm_ = bm;
      unsigned long long addr = 0;
      if (bm_mem_mmap_device_mem(bm, &ion_, &addr) != BM_SUCCESS || !addr) {
        close();
        return false;
      }
      data_ = reinterpret_cast<uint8_t*>(addr);
    } else if (placement == "host" ||
               (placement == "auto" && host_available_bytes() > bytes + (uint64_t(reserve_gib) << 30))) {
      host_.reset(new (std::nothrow) uint8_t[payload]);
      if (!host_) return false;
      data_ = host_.get();
    } else {
      map_ = ::mmap(nullptr, bytes, PROT_READ, MAP_SHARED, f.fd, 0);
      if (map_ == MAP_FAILED) return false;
      data_ = static_cast<uint8_t*>(map_) + h.data_offset;
    }
    if (map_ == MAP_FAILED && !read_all(f.fd, data_, payload, h.data_offset)) {
      close();
      return false;
    }
    bytes_ = bytes;
    return true;
  }

  uint32_t vocab_size() const { return header_.vocab_size; }
  uint64_t bytes() const { return bytes_; }

  void lookup_bf16(int32_t token, uint16_t* dst) const {
    const auto& h = header_;
    const size_t id = uint32_t(token) < h.vocab_size ? uint32_t(token) : 0;
    const auto* row = data_ + id * h.row_stride;
    if (h.magic == kBf16) std::memcpy(dst, row, h.row_stride);
    else if (h.magic == emw8::kEmbedW8Magic) emw8::embed_unpack_row_bf16(row, h.hidden_size, dst);
    else q4cpu::embed_unpack_row_bf16(row, h.hidden_size, dst);
  }

  void close() {
    if (map_ != MAP_FAILED) ::munmap(map_, bytes_);
    if (bm_) {
      if (data_) bm_mem_unmap_device_mem(bm_, data_, ion_.size);
      bm_free_device(bm_, ion_);
    }
    host_.reset();
    data_ = nullptr;
    map_ = MAP_FAILED;
    bm_ = nullptr;
    bytes_ = 0;
  }

 private:
  static bool read_all(int fd, void* dst, size_t n, off_t offset) {
    auto* p = static_cast<uint8_t*>(dst);
    while (n) {
      const ssize_t got = ::pread(fd, p, n, offset);
      if (got < 0 && errno == EINTR) continue;
      if (got <= 0) return false;
      n -= got;
      p += got;
      offset += got;
    }
    return true;
  }

  static constexpr uint32_t kBf16 = 0x46424d45u;
  emw8::EmbedW8Header header_{};
  uint8_t* data_ = nullptr;
  void* map_ = MAP_FAILED;
  uint64_t bytes_ = 0;
  std::unique_ptr<uint8_t[]> host_;
  bm_device_mem_t ion_{};
  bm_handle_t bm_ = nullptr;
};

}  // namespace cv84x6
