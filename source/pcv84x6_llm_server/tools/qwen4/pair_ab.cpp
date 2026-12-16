// Two independent single-query BF16 attentions versus the paired graph.
// The directory contains qwen4_cb_fa_{64,128,512,2304}.bmodel and qwen4_pair_fa.bmodel.
// For sparse pairs, add qwen4_pair_qsa_fa.bmodel and pass "sparse" after the directory.
// The reference runs single-query FA on independently CPU-gathered windows.
// g++ -std=c++17 -O2 pair_ab.cpp -I$SDK/include -L$SDK/lib -lbmrt -lbmlib -o pair_ab
#include <bmruntime_interface.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
void check(bool value) {
  if (!value) throw std::runtime_error("invalid FA model, shape or device operation");
}
using Words = std::vector<uint16_t>;
using Clock = std::chrono::steady_clock;
uint16_t bf16(float x) {
  uint32_t u;
  std::memcpy(&u, &x, sizeof(u));
  return uint16_t(u >> 16);
}
double median(std::vector<double> data) {
  std::sort(data.begin(), data.end());
  return data[data.size() / 2];
}
bool compare(bm_handle_t h, void* rt, const bm_net_info_t* pair, int stage, bool sparse) {
  auto& spec = pair->stages[stage];
  const int win = sparse ? 2304 : spec.input_shapes[1].dims[1];
  const int groups = sparse ? spec.input_shapes[1].dims[0] : 0;
  const int width = sparse ? 5 : 4;
  const auto name = "qwen4_cb_fa_" + std::to_string(win);
  auto* single = bmrt_get_network_info(rt, name.c_str());
  check(single && single->input_num == 4 && single->output_num == 1 && single->stage_num == 1);
  bm_tensor_t src[10]{}, original[8]{}, ref[2]{}, dst[2]{};
  for (int i = 0; i < 8; ++i) {
    auto& shape = single->stages[0].input_shapes[i % 4];
    check(single->input_dtypes[i % 4] == BM_BFLOAT16 && bmrt_tensor(original + i, rt, BM_BFLOAT16, shape));
  }
  for (int i = 0; i < 2 * width; ++i) {
    auto& shape = spec.input_shapes[i];
    const auto dtype = i % width == 4 ? BM_INT32 : BM_BFLOAT16;
    check(pair->input_dtypes[i] == dtype && bmrt_tensor(src + i, rt, dtype, shape));
  }
  if (sparse) check(groups >= 2048 && groups <= 32768);
  for (int j = 0; j < 2; ++j) {
    check(single->output_dtypes[0] == BM_BFLOAT16 && pair->output_dtypes[j] == BM_BFLOAT16 &&
          bmrt_shape_count(&spec.output_shapes[j]) == 4096 &&
          bmrt_shape_count(&single->stages[0].output_shapes[0]) == 4096 &&
          bmrt_tensor(ref + j, rt, BM_BFLOAT16, spec.output_shapes[j]) &&
          bmrt_tensor(dst + j, rt, BM_BFLOAT16, spec.output_shapes[j]));
  }
  std::mt19937 rng(3532);
  auto run = [&](bool joined, int rounds) {
    auto start = Clock::now();
    for (int k = 0; k < rounds; ++k) {
      if (joined)
        check(bmrt_launch_tensor_ex(rt, pair->name, src, 2 * width, dst, 2, true, true));
      else
        for (int j = 0; j < 2; ++j)
          check(bmrt_launch_tensor_ex(rt, single->name, original + 4 * j, 4, ref + j, 1, true, true));
    }
    check(bm_thread_sync(h) == BM_SUCCESS);
    return std::chrono::duration<double, std::micro>(Clock::now() - start).count() / rounds;
  };
  int bad = 0, nonfinite = 0;
  std::vector<double> a, b;
  Words poison(4096, 0x7fc0), expected(4096), actual(4096);
  const int trials = sparse ? 8 : 32;
  for (int n = 0; n < trials; ++n) {
    for (int lane = 0; lane < 2; ++lane) {
      std::array<int32_t, 513> idx{};
      if (sparse) {
        for (int i = 0; i < 512; ++i) idx[i] = i * groups / 512 + int(rng() % (groups / 512));
        idx[511] = groups - 2;
        idx[512] = (n + lane) % 2 ? groups - 1 : 0;
        check(bm_memcpy_s2d(h, src[lane * width + 4].device_mem, idx.data()) == BM_SUCCESS);
      }
      for (int part = 0; part < 4; ++part) {
        auto& a = original[lane * 4 + part];
        auto& b = src[lane * width + part];
        Words words(bmrt_shape_count(&a.shape));
        auto next = [&]() {
          return bf16((int(rng() % 65536) - 32768) * (n % 4 == 1 ? 1.f / 4096 : 1.f / 32768));
        };
        if (sparse && (part == 1 || part == 2)) {
          check(size_t(groups) * 2048 == bmrt_shape_count(&b.shape));
          Words archive(groups * 2048, 0x7fc0);
          for (int i : idx) std::generate_n(archive.begin() + i * 2048, 2048, next);
          for (int i = 0; i < 513; ++i)
            std::copy_n(archive.begin() + idx[i] * 2048, 2048, words.begin() + i * 2048);
          check(bm_memcpy_s2d(h, b.device_mem, archive.data()) == BM_SUCCESS);
        } else {
          if (part == 3) {
            const int valid = sparse ? 2048 + (lane + n) % 5 : (n == 0 ? win : 1 + int(rng() % win));
            std::fill(words.begin() + valid, words.end(), bf16(-10000.f));
          } else
            std::generate(words.begin(), words.end(), next);
          check(words.size() == bmrt_shape_count(&b.shape));
          check(bm_memcpy_s2d(h, b.device_mem, words.data()) == BM_SUCCESS);
        }
        check(bm_memcpy_s2d(h, a.device_mem, words.data()) == BM_SUCCESS);
      }
    }
    for (auto& t : dst) check(bm_memcpy_s2d(h, t.device_mem, poison.data()) == BM_SUCCESS);
    run(false, 1);
    run(true, 1);
    for (int j = 0; j < 2; ++j) {
      check(bm_memcpy_d2s(h, expected.data(), ref[j].device_mem) == BM_SUCCESS);
      check(bm_memcpy_d2s(h, actual.data(), dst[j].device_mem) == BM_SUCCESS);
      for (int i = 0; i < 4096; ++i) {
        bad += expected[i] != actual[i];
        nonfinite += ((actual[i] & 0x7f80) == 0x7f80);
      }
    }
    for (int k = 0; k < 2; ++k) {
      bool joined = (n + k) % 2;
      (joined ? b : a).push_back(run(joined, 8));
    }
  }
  for (int i = 0; i < 2 * width; ++i) bm_free_device(h, src[i].device_mem);
  for (auto& t : original) bm_free_device(h, t.device_mem);
  for (auto& t : ref) bm_free_device(h, t.device_mem);
  for (auto& t : dst) bm_free_device(h, t.device_mem);
  if (sparse) std::printf("archive groups=%d ", groups);
  std::printf("pair win=%d bad=%d/%d nonfinite=%d us=%.2f/%.2f\n", win, bad, trials * 8192, nonfinite,
              median(a), median(b));
  return !bad && !nonfinite;
}
}  // namespace
int main(int argc, char** argv) {
  bool sparse = argc == 3 && std::string(argv[2]) == "sparse";
  if (!sparse && argc != 2) return 2;
  bm_handle_t h;
  check(bm_dev_request(&h, 0) == BM_SUCCESS);
  void* rt = bmrt_create(h);
  check(rt);
  const std::string root = argv[1];
  for (int win : {64, 128, 512, 2304})
    check(bmrt_load_bmodel(rt, (root + "/qwen4_cb_fa_" + std::to_string(win) + ".bmodel").c_str()));
  std::string name = sparse ? "qwen4_pair_qsa_fa" : "qwen4_pair_fa";
  check(bmrt_load_bmodel(rt, (root + "/" + name + ".bmodel").c_str()));
  auto* pair = bmrt_get_network_info(rt, name.c_str());
  check(pair && pair->input_num == (sparse ? 10 : 8) && pair->output_num == 2 &&
        pair->stage_num == (sparse ? 5 : 4));
  bool pass = true;
  for (int i = 0; i < pair->stage_num; ++i) pass &= compare(h, rt, pair, i, sparse);
  bmrt_destroy(rt);
  bm_dev_free(h);
  return !pass;
}
