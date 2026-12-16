// Check Qwen4 BF16 QSA query+score against the two native networks.
// g++ -std=c++17 -O2 qsa_ab.cpp -I$SDK/include -L$SDK/lib -lbmrt -lbmlib -o qsa_ab
// ./qsa_ab qsa_group_3.bmodel qwen4_qsa_score.bmodel qwen4_qsa_query_03.bmodel
#include <bmruntime_interface.h>

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <random>
#include <stdexcept>
#include <vector>

namespace {
void check(bool ok) {
  if (!ok) throw std::runtime_error("invalid QSA test or device failure");
}
using Words = std::vector<uint16_t>;
using Clock = std::chrono::steady_clock;
struct Graph {
  bm_handle_t h;
  void* rt;
  const bm_net_info_t* net = nullptr;
  Graph(bm_handle_t h, const char* path, const char* label, int inputs, int outputs)
      : h(h), rt(bmrt_create(h)) {
    check(rt && bmrt_load_bmodel(rt, path));
    net = bmrt_get_network_info(rt, label);
    check(net && net->input_num == inputs && net->output_num == outputs && !net->is_dynamic &&
          net->addr_mode == ADDR_MODE_IO_TAG && net->core_num == 4);
  }
  ~Graph() { bmrt_destroy(rt); }
  bm_tensor_t input(int stage, int i) const {
    bm_tensor_t t{};
    check(bmrt_tensor(&t, rt, net->input_dtypes[i], net->stages[stage].input_shapes[i]));
    return t;
  }
  bm_tensor_t output(int stage, int i) const {
    bm_tensor_t t{};
    check(bmrt_tensor(&t, rt, net->output_dtypes[i], net->stages[stage].output_shapes[i]));
    return t;
  }
  void run(bm_tensor_t* x, bm_tensor_t* y) const {
    check(bmrt_launch_tensor_ex(rt, net->name, x, net->input_num, y, net->output_num, true, true));
  }
};

uint16_t bf16(float x) {
  uint32_t u;
  std::memcpy(&u, &x, 4);
  return uint16_t(u >> 16);
}
double micros(Clock::time_point t) {
  return std::chrono::duration<double, std::micro>(Clock::now() - t).count();
}

bool compare(bm_handle_t h, char** argv) {
  Graph group(h, argv[1], "qsa_group_3", 3, 2), score(h, argv[2], "qwen4_qsa_score", 2, 1),
      fused(h, argv[3], "qwen4_qsa_query_03", 4, 1);
  std::mt19937 gen(12345);
  std::uniform_real_distribution<float> uni(-1.f, 1.f);
  constexpr int trials = 8;
  int bad = 0;
  int q = -1;
  for (int j = 0; j < group.net->stage_num; ++j)
    if (group.net->stages[j].input_shapes[0].dims[0] == 1) q = j;
  check(q >= 0);
  bm_tensor_t hidden = group.input(q, 0), cos = group.input(q, 1), sin = group.input(q, 2);
  bm_tensor_t g_in[] = {hidden, cos, sin}, g_out[] = {group.output(q, 0), group.output(q, 1)};
  check(hidden.dtype == BM_BFLOAT16 && bmrt_shape_count(&hidden.shape) == 2048 && cos.dtype == BM_FLOAT32 &&
        sin.dtype == BM_FLOAT32 && bmrt_shape_count(&cos.shape) == 64 && bmrt_shape_count(&sin.shape) == 64);
  for (int i = 0; i < fused.net->stage_num; ++i) {
    int groups = fused.net->stages[i].input_shapes[3].dims[0], idx = -1;
    for (int j = 0; j < score.net->stage_num; ++j) {
      const auto& s = score.net->stages[j];
      if (s.input_shapes[0].dims[0] == 1 && s.input_shapes[1].dims[0] == groups) idx = j;
    }
    check(idx >= 0 && groups >= 1024 && groups <= 32768);
    bm_tensor_t keys = score.input(idx, 1), ref = score.output(idx, 0), test = fused.output(i, 0);
    bm_tensor_t score_in[] = {g_out[0], keys}, in[] = {hidden, cos, sin, keys};
    check(keys.dtype == BM_BFLOAT16 && test.dtype == BM_BFLOAT16 && ref.dtype == BM_BFLOAT16 &&
          bmrt_shape_count(&keys.shape) == size_t(groups) * 128 && bmrt_shape_count(&test.shape) == size_t(groups) &&
          bmrt_shape_count(&ref.shape) == size_t(groups));
    Words k(groups * 128), x(2048), a(groups), b(groups), poison(groups, 0x7fc0);
    std::vector<float> c(64), s(64);
    double orig = 0, joined = 0;
    int diffs = 0, nonfinite = 0;
    for (int t = 0; t < trials; ++t) {
      for (auto& v : k) v = bf16(uni(gen));
      for (auto& v : x) v = bf16(uni(gen));
      for (int r = 0; r < 64; ++r) {
        float phi = 32.f * uni(gen);
        c[r] = std::cos(phi);
        s[r] = std::sin(phi);
      }
      if (t == 0) std::fill(k.begin(), k.end(), 0);
      check(bm_memcpy_s2d(h, hidden.device_mem, x.data()) == BM_SUCCESS &&
            bm_memcpy_s2d(h, keys.device_mem, k.data()) == BM_SUCCESS &&
            bm_memcpy_s2d(h, cos.device_mem, c.data()) == BM_SUCCESS &&
            bm_memcpy_s2d(h, sin.device_mem, s.data()) == BM_SUCCESS &&
            bm_memcpy_s2d(h, ref.device_mem, poison.data()) == BM_SUCCESS &&
            bm_memcpy_s2d(h, test.device_mem, poison.data()) == BM_SUCCESS);
      auto start = Clock::now();
      group.run(g_in, g_out);
      score.run(score_in, &ref);
      check(bm_thread_sync(h) == BM_SUCCESS);
      orig += micros(start);
      start = Clock::now();
      fused.run(in, &test);
      check(bm_thread_sync(h) == BM_SUCCESS);
      joined += micros(start);
      check(bm_memcpy_d2s(h, a.data(), ref.device_mem) == BM_SUCCESS &&
            bm_memcpy_d2s(h, b.data(), test.device_mem) == BM_SUCCESS);
      for (int j = 0; j < groups; ++j) {
        diffs += a[j] != b[j];
        nonfinite += ((a[j] & 0x7f80) == 0x7f80 || (b[j] & 0x7f80) == 0x7f80);
      }
    }
    std::printf("QSA groups=%d mismatch=%d/%d nonfinite=%d us=%.2f/%.2f\n", groups, diffs, groups * trials,
                nonfinite, orig / trials, joined / trials);
    std::fflush(stdout);
    bad += diffs + nonfinite;
    for (const auto& t : {ref, test, keys}) bm_free_device(h, t.device_mem);
  }
  for (const auto& t : g_in) bm_free_device(h, t.device_mem);
  for (const auto& t : g_out) bm_free_device(h, t.device_mem);
  return bad == 0;
}
}  // namespace
int main(int argc, char** argv) {
  if (argc != 4) return 2;
  bm_handle_t h = nullptr;
  check(bm_dev_request(&h, 0) == BM_SUCCESS);
  bool ok = compare(h, argv);
  bm_dev_free(h);
  return ok ? 0 : 1;
}
