#pragma once

#include <stdexcept>
#include <cstdint>
#include <fstream>
#include <string>
#include <unistd.h>

// Independent wire fixture. Exercise each engine's real open/rollback path
// with a legacy table beside a malformed preferred table, then BF16 alone.
template<class Open, class Close>
void check_bf16_open(const std::string& dir, uint32_t vocab, uint32_t hidden, Open open, Close close) {
  auto require = [](bool ok, const char* what) {
    if (!ok) throw std::runtime_error(what);
  };
  const auto legacy = dir + "/embed_w8.bin";
  const auto path = dir + "/embed_bf16.bin";
  uint32_t hdr[16] = {0x46424d45, 1, vocab, hidden, 0, hidden * 2, 64};
  auto write_header = [&] {
    std::ofstream f(path, std::ios::binary);
    f.write(reinterpret_cast<const char*>(hdr), sizeof hdr);
    require(f.good(), "write EMBF header");
  };
  write_header();
  require(!open(), "invalid preferred EMBF accepted");
  const auto size = 64 + int64_t(vocab) * hidden * 2;
  hdr[6] = 0;
  write_header();
  require(!truncate(path.c_str(), size), "size sparse EMBF");
  require(!open(), "invalid preferred EMBF accepted");
  hdr[6] = 64;
  write_header();
  require(!truncate(path.c_str(), size), "size sparse EMBF");
  require(!rename(legacy.c_str(), (legacy + ".bak").c_str()), "hide legacy table");
  void* engine = open();
  require(engine, "open valid EMBF");
  close(engine);
  require(!rename((legacy + ".bak").c_str(), legacy.c_str()), "restore legacy table");
  require(!unlink(path.c_str()), "remove test EMBF");
}
