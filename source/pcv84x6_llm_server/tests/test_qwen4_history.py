"""Verify the QSA transition against fake BMRuntime on a host with SDK headers."""

import os
from pathlib import Path
import shutil
import subprocess

import pytest

ROOT = Path(__file__).resolve().parents[1]

# Reuse both 141-net fixtures and the real launch recorder, including the device
# addresses. A token-only check cannot detect a regression to the host round trip.
PROBE = r"""
#define main original_qwen4_main
#include "test_qwen4_fast_engine.cpp"
#undef main

int main() {
  write_synthetic_ext_weights(".");
  for (bool tier2 : {false, true}) {
    fake_bm::reset();
    FakeNetHolder nets;
    populate_141_p1_shift_nets(nets, 2304, 16384, tier2);
    setenv("CV_Q4F_ION_KV", "1", 1);
    setenv("CV_Q4F_PLE_MEM", "host", 1);
    setenv("CV_Q4F_PACKED_SCALES", "host", 1);
    setenv("CV_Q4F_PLE_ASYNC_WARMUP", tier2 ? "1" : "0", 1);
    void* h = cv_q4f_open("./model.bmodel", 0, 248044, 16384);
    if (!h || !cv_q4f_ple_wait_warmup(h, 5000)) return 2;
    CvQ4fPleStats stats{};
    cv_q4f_ple_stats(h, &stats);
    CHECK(stats.warmup_done && (stats.warmup_loaded_rows > 0) == tier2, "host warmup");

    // Long prefill starts QSA at 2048. Decode has three uncompressed rows at 2051.
    for (int tail : {0, 3}) {
      fake_bm::launches.clear();
      CHECK(cv_q4f_reset(h), "reset");
      std::vector<int32_t> ids(2048, 13);
      int next = -1;
      auto append = [&](int n) {
        return cv_q4f_append(h, ids.data(), n, nullptr, nullptr, 0, &next, nullptr);
      };
      CHECK(append(2048), "dense prefix");
      uint64_t mixed = 0;
      for (const auto& l : fake_bm::launches) {
        if (l.net == "qwen4_pf_L3_pre") mixed = l.out_addrs.at(5);
      }
      CHECK(mixed != 0, "device mixed history");
      for (int j = 0; j < tail; ++j) CHECK(append(1), "tail");
      fake_bm::launches.clear();
      CHECK(append(tail ? 1 : 2048), "transition");

      std::vector<uint64_t> keys;
      uint64_t score = 0;
      for (const auto& l : fake_bm::launches) {
        if (l.net == "qwen4_qsa_score") {
          score = l.in_addrs.at(1);
          break;
        }
        if (l.net == "qsa_group_3" && l.in_dims[0][0] == 256 && keys.size() < 8) {
          CHECK(l.in_addrs.at(0) == mixed + keys.size() * 256 * 2048 * 2, "BF16 input view");
          keys.push_back(l.out_addrs.at(1));
        }
      }
      CHECK(keys.size() == 8 && score != 0, "eight full chunks");
      for (size_t i = 0; i < keys.size(); ++i) {
        CHECK(keys[i] == score + i * 64 * 128 * 2, "write directly into score keys");
      }
      CHECK(cv_q4f_length(h) == (tail ? 2052 : 4096), "no omitted or repeated rows");
      // Finish two more groups. At 4104 the dense mixed buffer cannot cover
      // this position, and a completed group must have no host tail to fetch.
      for (int j = 0; j < 8; ++j) CHECK(append(1), "decode complete groups");
      std::vector<uint8_t> data(cv_q4f_snapshot_size(h));
      size_t n = 0;
      CHECK(cv_q4f_snapshot_save(h, data.data(), data.size(), &n), "save");
      CHECK(cv_q4f_reset(h) && cv_q4f_snapshot_restore(h, data.data(), n), "restore");
      CHECK(append(1), "decode after restore");
    }
    cv_q4f_close(h);
    CHECK(fake_bm::active_mmaps.empty() && fake_bm::active_allocs.empty(), "cleanup");
    fake_bm::coeff_infos.clear();
  }
  return g_fail ? 1 : 0;
}
"""


def test_qwen4_history(tmp_path):
    sdk = Path(os.getenv("LIBSOPHON_INCLUDE", "/opt/sophon/libsophon-current/include"))
    cxx = shutil.which("g++") or shutil.which("clang++")
    if not cxx or not (sdk / "bmruntime_interface.h").is_file():
        pytest.skip("requires a C++17 compiler and LIBSOPHON_INCLUDE")
    probe = tmp_path / "history.cpp"
    probe.write_text(PROBE, encoding="utf-8")
    exe = tmp_path / "history"
    subprocess.run(
        [
            cxx, "-std=c++17", "-O1", "-pthread", f"-I{sdk}", "-Inative/include",
            "-Itests/native", "native/src/qwen4_fast_engine.cpp", "tests/native/fake_bm.cpp",
            probe, "-o", exe,
        ],
        cwd=ROOT, check=True,
    )
    subprocess.run([exe], cwd=tmp_path, check=True)
