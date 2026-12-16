// Check the exact BF16 permutation of the Qwen4 KV gather or CB scatter.
// Build with g++ -O2 -std=c++17 rows_ab.cpp -I$SDK/include -L$SDK/lib -lbmrt -lbmlib -o rows_ab
// ./rows_ab qwen4_qsa_kv_gather.bmodel [another.bmodel ...]
#include <bmruntime_interface.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <numeric>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
void check(bool ok) {
  if (!ok) throw std::runtime_error("unexpected layout or device failure");
}

using Words = std::vector<uint16_t>;
using Clock = std::chrono::steady_clock;

void measure(bm_handle_t h, void* rt, const bm_net_info_t& net, int stage, int batch) {
  const auto& st = net.stages[stage];
  const int count = batch ? batch : st.input_shapes[2].dims[0];
  const int groups = st.input_shapes[0].dims[0];
  check(!net.is_dynamic && net.core_num == 4 && net.addr_mode == ADDR_MODE_IO_TAG &&
        net.input_num == (batch ? 1 : 3) && net.output_num == (batch ? 3 * batch : 2));
  std::vector<bm_tensor_t> in(net.input_num), out(net.output_num);
  std::vector<Words> inputs, expected;
  std::mt19937 rng(3532 + count);
  for (int i = 0; i < net.input_num; ++i) {
    const auto dtype = i == 2 ? BM_INT32 : BM_BFLOAT16;
    check(net.input_dtypes[i] == dtype && bmrt_tensor(&in[i], rt, dtype, st.input_shapes[i]));
    if (i == 2) continue;
    auto& x = inputs.emplace_back(bmrt_shape_count(&in[i].shape));
    check(x.size() == size_t(groups) * (batch ? 3072 : 2048));
    // All bit patterns, including NaNs and signed zeros, must survive.
    uint32_t bits = rng();
    for (auto& w : x) {
      bits = bits * 1664525u + 1013904223u;
      w = bits >> 16;
    }
    check(bm_memcpy_s2d(h, in[i].device_mem, x.data()) == BM_SUCCESS);
  }
  if (batch) {
    size_t offset = 0;
    for (int j = 0; j < net.output_num; ++j) {
      const int n = j < 2 * batch ? 512 : 2048;
      expected.emplace_back(inputs[0].begin() + offset, inputs[0].begin() + offset + n);
      offset += n;
    }
  } else {
    std::vector<int32_t> idx(count);
    for (auto& i : idx) i = rng() % groups;
    idx.front() = 0;
    idx[count - 1] = idx[count - 2] = groups - 1;
    check(bm_memcpy_s2d(h, in[2].device_mem, idx.data()) == BM_SUCCESS);
    for (auto& x : inputs) {
      auto& y = expected.emplace_back(count * 2048);
      for (int i = 0; i < count; ++i) std::copy_n(&x[idx[i] * 2048], 2048, &y[i * 2048]);
    }
  }
  for (int i = 0; i < net.output_num; ++i) {
    check(net.output_dtypes[i] == BM_BFLOAT16 && bmrt_tensor(&out[i], rt, BM_BFLOAT16, st.output_shapes[i]));
    check(expected[i].size() == bmrt_shape_count(&out[i].shape));
    Words poison(expected[i].size(), 0x7fc0);
    check(bm_memcpy_s2d(h, out[i].device_mem, poison.data()) == BM_SUCCESS);
  }
  std::vector<double> us;
  for (int i = 0; i < 33; ++i) {
    auto t = Clock::now();
    check(bmrt_launch_tensor_ex(rt, net.name, in.data(), in.size(), out.data(), out.size(), true, true) &&
          bm_thread_sync(h) == BM_SUCCESS);
    if (i) us.push_back(std::chrono::duration<double, std::micro>(Clock::now() - t).count());
  }
  size_t wrong = 0, total = 0;
  for (int i = 0; i < net.output_num; ++i) {
    Words got(expected[i].size());
    check(bm_memcpy_d2s(h, got.data(), out[i].device_mem) == BM_SUCCESS);
    for (size_t j = 0; j < got.size(); ++j) wrong += got[j] != expected[i][j];
    total += got.size();
  }
  std::sort(us.begin(), us.end());
  std::printf("%s groups=%d count=%d diff=%zu/%zu median_us=%.3f\n", net.name, groups, count, wrong, total,
              us[us.size() / 2]);
  std::fflush(stdout);
  for (auto& t : in) bm_free_device(h, t.device_mem);
  for (auto& t : out) bm_free_device(h, t.device_mem);
  check(!wrong);
}
}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) return 2;
  bm_handle_t h;
  check(bm_dev_request(&h, 0) == BM_SUCCESS);
  for (int a = 1; a < argc; ++a) {
    void* rt = bmrt_create(h);
    check(rt && bmrt_load_bmodel(rt, argv[a]));
    std::puts(argv[a]);
    const char** names = nullptr;
    bmrt_get_network_names(rt, &names);
    check(names && bmrt_get_network_number(rt) == 1);
    const auto* net = bmrt_get_network_info(rt, names[0]);
    std::free(names);
    check(net);
    int batch = 0;
    if (std::strcmp(net->name, "qwen4_qsa_kv_gather") != 0)
      check(std::sscanf(net->name, "qwen4_cb_scatter_b%d", &batch) == 1 && batch >= 5 && batch <= 8);
    for (int s = 0; s < net->stage_num; ++s) measure(h, rt, *net, s, batch);
    bmrt_destroy(rt);
  }
  bm_dev_free(h);
}
