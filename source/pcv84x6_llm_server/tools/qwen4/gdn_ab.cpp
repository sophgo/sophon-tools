// Compare both BF16 outputs of static qwen4_pf_gdn stages on an idle SoC.
// g++ -std=c++17 -O2 gdn_ab.cpp -I$SDK/include -L$SDK/lib -lbmrt -lbmlib -o gdn_ab
// ./gdn_ab reference.bmodel candidate.bmodel 512
// Lengths above 1024 chain the stock 1024-row stage with its actual BF16 state.
// Times exclude host copies. Each reference chunk is separately fenced.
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
  if (!ok) throw std::runtime_error("unexpected GDN graph shape or device error");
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
  bm_tensor_t in[10]{}, out[2]{};

  Graph(bm_handle_t h, const char* path, int length) : h(h), rt(bmrt_create(h)) {
    check(rt && bmrt_load_bmodel(rt, path));
    net = bmrt_get_network_info(rt, "qwen4_pf_gdn");
    check(net && net->input_num == 10 && net->output_num == 2 && !net->is_dynamic &&
          net->addr_mode == ADDR_MODE_IO_TAG && net->core_num == 4);
    for (int i = 0; i < net->stage_num; ++i) {
      const auto& s = net->stages[i];
      if (s.input_shapes[0].dims[1] != length) continue;
      for (int j = 0; j < 10; ++j) {
        check(net->input_dtypes[j] == BM_BFLOAT16 && bmrt_tensor(in + j, rt, BM_BFLOAT16, s.input_shapes[j]));
      }
      for (int j = 0; j < 2; ++j) {
        check(net->output_dtypes[j] == BM_BFLOAT16 &&
              bmrt_tensor(out + j, rt, BM_BFLOAT16, s.output_shapes[j]));
      }
      return;
    }
    throw std::runtime_error("missing GDN stage");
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
    check(bmrt_launch_tensor_ex(rt, net->name, in, 10, out, 2, true, true));
    check(bm_thread_sync(h) == BM_SUCCESS);
    return std::chrono::duration<double, std::micro>(Clock::now() - start).count();
  }
};

void set_masks(Graph& a, Graph& b) {
  int C = a.in[6].shape.dims[0];
  check(C == b.in[6].shape.dims[0] && (C == 4 || C == 16 || C == 64));
  for (int i = 6; i <= 9; ++i) {
    Words mask(bmrt_shape_count(&a.in[i].shape));
    for (size_t k = 0; k < mask.size(); ++k) {
      int r = (k / C) % C, c = k % C, s = k / (C * C);
      bool active = i == 6   ? (r <= c)
                    : i == 7 ? (r >= c)
                    : i == 9 ? (r == c)
                             : ((r >> (s + 1)) == (c >> (s + 1)) && ((r >> s) & 1) && !((c >> s) & 1));
      mask[k] = bf16(active ? 1.f : 0.f);
    }
    a.put(i, mask);
    b.put(i, mask);
  }
}
double median(std::vector<double> times) {
  std::sort(times.begin(), times.end());
  return times[times.size() / 2];
}
}  // namespace

int main(int argc, char** argv) {
  if (argc < 4 || argc > 5) return 2;
  int length = std::atoi(argv[3]);
  int trials = argc > 4 ? std::atoi(argv[4]) : 8;
  if ((length != 4 && length != 16 && length != 64 && length != 256 && length != 512 && length != 1024 &&
       length != 2048) ||
      trials <= 0)
    return 2;
  bm_handle_t h;
  check(bm_dev_request(&h, 0) == BM_SUCCESS);
  size_t bad[2]{}, compared[2]{}, nonfinite[2]{};
  std::vector<double> base, test;
  {
    const int chunk = std::min(1024, length);
    const int parts = length / chunk;
    Graph a(h, argv[1], chunk), b(h, argv[2], length);
    std::mt19937 rng(3532);
    set_masks(a, b);
    Words state;
    for (int it = 0; it < trials; ++it) {
      std::array<Words, 6> inputs;
      for (int i = 0; i < 6; ++i) {
        auto& data = inputs[i];
        data.resize(bmrt_shape_count(&b.in[i].shape));
        std::generate(data.begin(), data.end(), [&]() {
          float x = int(rng() % 32768) / 32768.f;
          if (i == 3) return bf16(it % 4 == 0 ? 0.f : (it % 4 == 1 ? -.01f : -2.f) * x);
          if (i == 4) return bf16(it % 4 == 0 ? 0.f : x);
          if (i == 5 && it == 1) return bf16(0.f);
          return bf16((2 * x - 1) * (it % 4 == 2 ? 8.f : 1.f));
        });
        if (i == 5 && it > 1 && it % 2 == 0) data = state;
        b.put(i, data);
      }
      Words outputs;
      state = inputs[5];
      std::array<double, 5> reference{};
      for (int part = 0; part < parts; ++part) {
        for (int i = 0; i < 5; ++i) {
          const size_t n = bmrt_shape_count(&a.in[i].shape);
          check(inputs[i].size() == n * parts);
          auto start = inputs[i].begin() + part * n;
          Words rows(start, start + n);
          a.put(i, rows);
        }
        a.put(5, state);
        a.poison();
        a.run();
        auto y = a.get(0);
        outputs.insert(outputs.end(), y.begin(), y.end());
        state = a.get(1);
        for (auto& us : reference) us += a.run();
      }
      b.poison();
      b.run();
      for (int j = 0; j < 2; ++j) {
        const auto& expected = j == 1 ? state : outputs;
        auto actual = b.get(j);
        check(actual.size() == expected.size());
        for (size_t i = 0; i < actual.size(); ++i) {
          if (expected[i] != actual[i] && bad[j]++ < 5) {
            std::printf("trial=%d out=%d index=%zu expected=%04x actual=%04x\n", it, j, i, expected[i],
                        actual[i]);
          }
          nonfinite[j] += ((actual[i] & 0x7f80) == 0x7f80);
          ++compared[j];
        }
      }
      for (double us : reference) {
        base.push_back(us);
        test.push_back(b.run());
      }
    }
  }
  bm_dev_free(h);
  std::printf("GDN L=%d trials=%d output=%zu/%zu state=%zu/%zu nonfinite=%zu/%zu us=%.2f/%.2f\n", length,
              trials, bad[0], compared[0], bad[1], compared[1], nonfinite[0], nonfinite[1], median(base),
              median(test));
  return bad[0] || bad[1] || nonfinite[0] || nonfinite[1];
}
