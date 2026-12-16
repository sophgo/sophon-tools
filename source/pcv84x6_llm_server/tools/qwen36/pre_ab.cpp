// Compare Q, K, V, g, beta, Z and rolling convolution state bit for bit.
// g++ -std=c++17 -O2 pre_ab.cpp -I$SDK/include -L$SDK/lib -lbmrt -lbmlib -o pre_ab
// ./pre_ab reference.bmodel candidate.bmodel
#include <bmruntime_interface.h>

#include <algorithm>
#include <array>
#include <chrono>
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
  if (!ok) throw std::runtime_error("unexpected linear prefill graph shape or device error");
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
  bm_tensor_t in[2]{}, out[7]{};

  Graph(bm_handle_t h, const char* path, int length) : h(h), rt(bmrt_create(h)) {
    check(rt && bmrt_load_bmodel(rt, path));
    net = bmrt_get_network_info(rt, "qwen36_pf_L0_pre");
    check(net && net->input_num == 2 && net->output_num == 7 && !net->is_dynamic &&
          net->addr_mode == ADDR_MODE_IO_TAG && net->core_num == 4);
    for (int i = 0; i < net->stage_num; ++i) {
      const auto& s = net->stages[i];
      if (s.input_shapes[0].dims[1] != length) continue;
      for (int j = 0; j < 2; ++j) {
        check(net->input_dtypes[j] == BM_BFLOAT16 &&
              bmrt_tensor(in + j, rt, BM_BFLOAT16, s.input_shapes[j]));
      }
      for (int j = 0; j < 7; ++j) {
        check(net->output_dtypes[j] == BM_BFLOAT16 &&
              bmrt_tensor(out + j, rt, BM_BFLOAT16, s.output_shapes[j]));
      }
      return;
    }
    throw std::runtime_error("missing linear prefill stage");
  }
  ~Graph() {
    for (auto& t : in) bm_free_device(h, t.device_mem);
    for (auto& t : out) bm_free_device(h, t.device_mem);
    bmrt_destroy(rt);
  }
  void put(int i, Words& data) {
    check(data.size() == bmrt_shape_count(&in[i].shape));
    check(bm_memcpy_s2d(h, in[i].device_mem, data.data()) == BM_SUCCESS);
  }
  Words get(int i) {
    Words data(bmrt_shape_count(&out[i].shape));
    check(bm_memcpy_d2s(h, data.data(), out[i].device_mem) == BM_SUCCESS);
    return data;
  }
  void poison() {
    for (auto& t : out) {
      Words data(bmrt_shape_count(&t.shape), 0x7fc0);
      check(bm_memcpy_s2d(h, t.device_mem, data.data()) == BM_SUCCESS);
    }
  }
  double run() {
    auto start = Clock::now();
    check(bmrt_launch_tensor_ex(rt, net->name, in, 2, out, 7, true, true));
    check(bm_thread_sync(h) == BM_SUCCESS);
    return std::chrono::duration<double, std::micro>(Clock::now() - start).count();
  }
};

double median(std::vector<double> times) {
  std::sort(times.begin(), times.end());
  return times[times.size() / 2];
}
}  // namespace

int main(int argc, char** argv) {
  if (argc != 3) return 2;
  bm_handle_t h;
  check(bm_dev_request(&h, 0) == BM_SUCCESS);
  std::mt19937 rng(3524);
  Words history;
  size_t total = 0, diffs = 0, nonfinite = 0;
  for (int length : {4, 16, 64, 256, 512, 1024, 2048}) {
    Graph a(h, argv[1], length), b(h, argv[2], length);
    std::vector<double> base, test;
    size_t bad[7]{}, compared = 0;
    for (int trial = 0; trial < 4; ++trial) {
      for (int i = 0; i < 2; ++i) {
        Words data(bmrt_shape_count(&a.in[i].shape));
        if (trial == 2 && i == 1)
          data = history;
        else if (trial > 0) {
          std::generate(data.begin(), data.end(), [&]() {
            return bf16((int(rng() % 32768) - 16384) * (trial == 3 ? 1.f / 2048 : 1.f / 8192));
          });
        }
        a.put(i, data);
        b.put(i, data);
      }
      a.poison();
      b.poison();
      a.run();
      b.run();
      for (int j = 0; j < 7; ++j) {
        auto expected = a.get(j), actual = b.get(j);
        check(actual.size() == expected.size());
        if (j == 6) history = expected;
        for (size_t i = 0; i < actual.size(); ++i) {
          if (expected[i] != actual[i] && bad[j]++ < 2) {
            std::printf("trial=%d out=%d index=%zu expected=%04x actual=%04x\n", trial, j, i,
                        expected[i], actual[i]);
          }
          nonfinite += ((actual[i] & 0x7f80) == 0x7f80);
          ++compared;
        }
      }
      for (int rep = 0; rep < 5; ++rep) {
        base.push_back(a.run());
        test.push_back(b.run());
      }
    }
    std::printf("pre L=%d diff=", length);
    for (auto count : bad) {
      std::printf("%zu,", count);
      diffs += count;
    }
    std::printf(" n=%zu us=%.2f/%.2f\n", compared, median(base), median(test));
    total += compared;
  }
  bm_dev_free(h);
  std::printf("pre diff=%zu/%zu nonfinite=%zu\n", diffs, total, nonfinite);
  return diffs || nonfinite;
}
