// SoC-only microbenchmark. Use independently built, weight-free qwen36_pf_fa
// subgraphs. No service, driver configuration or production weights needed.
// g++ -std=c++17 -O2 fa_ab.cpp -I$SDK/include -L$SDK/lib -lbmrt -lbmlib -o fa_ab
// ./fa_ab original.bmodel candidate.bmodel 128 65792
// ./fa_ab original.bmodel candidate.bmodel 2048 4096 --causal
#include <bmruntime_interface.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <stdexcept>
#include <vector>

namespace {
using Words = std::vector<uint16_t>;
using Clock = std::chrono::steady_clock;
void check(bool ok) {
  if (!ok) throw std::runtime_error("unexpected graph shape or device error");
}

uint16_t bf16(float x) {
  uint32_t u;
  std::memcpy(&u, &x, sizeof(u));
  return static_cast<uint16_t>(u >> 16);
}

struct Graph {
  bm_handle_t h;
  void* rt;
  const bm_net_info_t* net;
  bm_tensor_t in[4]{}, out{};
  int m, k;

  Graph(bm_handle_t h, const char* path, int m, int k, bool causal)
      : h(h), rt(bmrt_create(h)), m(m), k(k) {
    check(rt && bmrt_load_bmodel(rt, path));
    net = bmrt_get_network_info(rt, causal ? "qwen36_pf_fa_causal" : "qwen36_pf_fa");
    check(net && net->input_num == (causal ? 3 : 4) && net->output_num == 1 && !net->is_dynamic);
    for (int i = 0; i < net->stage_num; ++i) {
      const auto& s = net->stages[i];
      if (s.input_shapes[0].dims[1] != m || s.input_shapes[1].dims[1] != k) continue;
      const size_t lengths[] = {size_t(m) * 4096, size_t(k) * 512, size_t(k) * 512, size_t(m) * k};
      for (int j = 0; j < net->input_num; ++j) {
        check(net->input_dtypes[j] == BM_BFLOAT16 && bmrt_shape_count(&s.input_shapes[j]) == lengths[j]);
        check(bmrt_tensor(in + j, rt, BM_BFLOAT16, s.input_shapes[j]));
      }
      check(net->output_dtypes[0] == BM_BFLOAT16 && bmrt_shape_count(s.output_shapes) == lengths[0]);
      check(bmrt_tensor(&out, rt, BM_BFLOAT16, s.output_shapes[0]));
      return;
    }
    throw std::runtime_error("requested stage missing");
  }
  ~Graph() {
    for (int i = 0; i < net->input_num; ++i) bm_free_device(h, in[i].device_mem);
    bm_free_device(h, out.device_mem);
    bmrt_destroy(rt);
  }
  void put(int i, Words& data) {
    check(bmrt_shape_count(&in[i].shape) == data.size());
    check(bm_memcpy_s2d(h, in[i].device_mem, data.data()) == BM_SUCCESS);
  }
  Words get() {
    Words data(size_t(m) * 4096);
    check(bm_memcpy_d2s(h, data.data(), out.device_mem) == BM_SUCCESS);
    return data;
  }
  double run() {
    auto t = Clock::now();
    check(bmrt_launch_tensor_ex(rt, net->name, in, net->input_num, &out, 1, true, true));
    check(bm_thread_sync(h) == BM_SUCCESS);
    return std::chrono::duration<double, std::micro>(Clock::now() - t).count();
  }
};

double median(std::vector<double>& xs) {
  std::sort(xs.begin(), xs.end());
  return xs[xs.size() / 2];
}
}  // namespace

int main(int argc, char** argv) {
  if (argc < 5 || argc > 6) return 2;
  const int m = std::atoi(argv[3]), history = std::atoi(argv[4]);
  const bool causal = argc == 6 && std::strcmp(argv[5], "--causal") == 0;
  const int k = argc == 6 && !causal ? std::atoi(argv[5]) : history;
  // Short query tiles at very large K are excluded by the production engine.
  if (m <= 0 || m > (causal ? 2048 : 256) || k < m || history < k ||
      history > (causal ? 16384 : 131072) || (m < 64 && history > m * 4160))
    return 2;
  bm_handle_t h;
  check(bm_dev_request(&h, 0) == BM_SUCCESS);
  size_t mismatches = 0, compared = 0, nonfinite = 0;
  std::vector<double> base, test;
  {
    Graph a(h, argv[1], m, history, causal), b(h, argv[2], m, k, causal);
    std::mt19937 rng(3524);
    for (int it = 0; it < 3; ++it) {
      for (int i = 0; i < 3; ++i) {
        Words data(i == 0 ? size_t(m) * 4096 : size_t(k) * 512);
        std::generate(data.begin(), data.end(), [&]() {
          return bf16((int(rng() % 32768) - 16384) * (it == 2 ? 1.f / 2048 : 1.f / 8192));
        });
        b.put(i, data);
        if (i) data.resize(size_t(history) * 512, uint16_t(0));
        a.put(i, data);
      }
      if (!causal) {
        Words mask(size_t(m) * k, bf16(-10000.f));
        const int offset = it == 0 ? k - m : it == 1 ? (k - m) / 2 : 0;
        for (int i = 0; i < m; ++i) {
          std::fill_n(mask.data() + size_t(i) * k, offset + i + 1, uint16_t(0));
        }
        b.put(3, mask);
        Words padded(size_t(m) * history, bf16(-10000.f));
        for (int i = 0; i < m; ++i)
          std::copy_n(mask.data() + size_t(i) * k, k, padded.data() + size_t(i) * history);
        a.put(3, padded);
      }
      a.run();
      b.run();
      auto expected = a.get(), actual = b.get();
      for (size_t i = 0; i < expected.size(); ++i) {
        mismatches += expected[i] != actual[i];
        nonfinite += ((actual[i] & 0x7f80) == 0x7f80);
        ++compared;
      }
      for (int rep = 0; rep < 5; ++rep) {
        base.push_back(a.run());
        test.push_back(b.run());
      }
    }
  }
  bm_dev_free(h);
  std::printf("fa m=%d k=%d reference_k=%d diff=%zu/%zu nonfinite=%zu median_us=%.2f/%.2f\n", m, k,
              history, mismatches, compared, nonfinite, median(base), median(test));
  return mismatches || nonfinite;
}
