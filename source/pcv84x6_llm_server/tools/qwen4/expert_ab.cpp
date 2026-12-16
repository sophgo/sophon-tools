// Compare candidate prefill MoE buckets with their original, padded M stages.
// Usage: expert_ab ORIGINAL_DIRECTORY CANDIDATE_DIRECTORY [WIDTH [REFERENCE_WIDTH]]
// Each reference width must divide the candidate width. Use its smallest sufficient row bucket.
// g++ -std=c++17 -O2 expert_ab.cpp -I$SDK/include -L$SDK/lib -lbmrt -lbmlib -o expert_ab
#include <bmruntime_interface.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using Words = std::vector<uint16_t>;
using Clock = std::chrono::steady_clock;
constexpr int kMaxRows = 1024, kHidden = 2048;
void check(bool ok) {
  if (!ok) throw std::runtime_error("unexpected expert graph layout or device error");
}

struct Model {
  bm_handle_t h;
  void* rt;
  const bm_net_info_t* net;
  int count;

  Model(bm_handle_t h, const std::string& dir, int n) : h(h), rt(bmrt_create(h)), count(n) {
    std::string name = "qwen4_pf_expert_mlp";
    if (n != 1) name += "_" + std::to_string(n) + "x";
    check(rt && bmrt_load_bmodel(rt, (dir + "/" + name + ".bmodel").c_str()));
    net = bmrt_get_network_info(rt, name.c_str());
    check(net && (net->input_num == 1 + 4 * n || net->input_num == 1 + 2 * n) && net->output_num == 1 &&
          !net->is_dynamic);
  }
  ~Model() { bmrt_destroy(rt); }

  std::vector<int> sizes() const {
    std::vector<int> result;
    for (int i = 0; i < net->stage_num; ++i) result.push_back(net->stages[i].input_shapes[0].dims[1]);
    return result;
  }

  Words run(int rows, int lane, const Words& x, const std::vector<Words>& weights, double* median_us) const {
    auto ms = sizes();
    const auto pos = std::find(ms.begin(), ms.end(), rows);
    check(pos != ms.end() && rows <= kMaxRows);
    const auto& stage = net->stages[pos - ms.begin()];
    std::vector<bm_tensor_t> in(net->input_num);
    bm_tensor_t out{};
    Words host(count * rows * kHidden);
    for (int i = 0; i < count; ++i) {
      auto src = x.begin() + size_t(i + lane) * kMaxRows * kHidden;
      std::copy_n(src, rows * kHidden, host.begin() + size_t(i) * rows * kHidden);
    }
    const int tensors = (net->input_num - 1) / count;
    bm_device_mem_t bank{};
    constexpr int MiB = 1 << 20;
    if (tensors == 2) check(bm_malloc_device_byte(h, &bank, 399 * MiB) == BM_SUCCESS);
    for (int i = 0; i < net->input_num; ++i) {
      if (i && tensors == 2) {
        const int j = (i - 1) / 2, e = (255 - 37 * (j + lane)) & 255;
        const int base = (j + lane) * 4;
        auto mem = [&](int off, int size) {
          check(off >= 0 && off + size <= 399 * MiB);
          return bm_mem_from_device(bm_mem_get_device_addr(bank) + off, size);
        };
        auto write = [&](int off, const Words& w) {
          check(bm_memcpy_s2d(h, mem(off, w.size() * 2), const_cast<uint16_t*>(w.data())) == BM_SUCCESS);
        };
        const int off = (i % 2) ? (8 * MiB + e * MiB / 2) : (e * 16384);
        const int bytes = (i % 2) ? (517 * MiB / 2) : (25281 * 16384);
        bmrt_tensor_with_device(&in[i], mem(off, bytes), net->input_dtypes[i], stage.input_shapes[i]);
        check(bmrt_tensor_bytesize(&in[i]) == size_t(bytes));
        if (i % 2) {
          write(off + 258 * MiB, weights.at(base));
          write(off, weights.at(base + 1));
          write(off + 129 * MiB, weights.at(base + 2));
        } else {
          const auto& pairs = weights.at(base + 3);
          int offsets[3] = {4 * MiB, 395 * MiB, 0};
          for (int t = 0; t < 3; ++t) {
            Words sc(8192);
            for (int u = 0; u < 8192; ++u) {
              int k = t == 2 ? (u % 4) * 2048 + u / 4 : (u / 16 % 16) * 512 + (u / 256) * 16 + u % 16;
              sc[k] = pairs[t * 16384 + 2 * u + 1];
            }
            write(off + offsets[t], sc);
          }
        }
        continue;
      }
      check(bmrt_tensor(&in[i], rt, net->input_dtypes[i], stage.input_shapes[i]));
      const int base = 4 * (lane + (i - 1) / tensors);
      const int part = (i - 1) % tensors;
      const auto& raw = i ? weights.at(base + part) : host;
      check(bmrt_tensor_bytesize(&in[i]) == raw.size() * 2);
      check(bm_memcpy_s2d(h, in[i].device_mem, const_cast<uint16_t*>(raw.data())) == BM_SUCCESS);
    }
    check(bmrt_tensor(&out, rt, net->output_dtypes[0], stage.output_shapes[0]));
    check(net->output_dtypes[0] == BM_BFLOAT16 && bmrt_tensor_bytesize(&out) == host.size() * 2);
    auto submit = [&]() {
      check(bmrt_launch_tensor_ex(rt, net->name, in.data(), net->input_num, &out, 1, true, true));
    };
    submit();
    check(bm_thread_sync(h) == BM_SUCCESS);
    std::vector<double> samples;
    for (int rep = 0; rep < 5; ++rep) {
      auto t = Clock::now();
      for (int step = 0; step < 12; ++step) submit();
      check(bm_thread_sync(h) == BM_SUCCESS);
      samples.push_back(std::chrono::duration<double, std::micro>(Clock::now() - t).count() / 12.);
    }
    std::sort(samples.begin(), samples.end());
    *median_us = samples[2];
    check(bm_memcpy_d2s(h, host.data(), out.device_mem) == BM_SUCCESS);
    if (tensors == 2) {
      bm_free_device(h, bank);
      bm_free_device(h, in[0].device_mem);
    } else {
      for (auto& t : in) bm_free_device(h, t.device_mem);
    }
    bm_free_device(h, out.device_mem);
    return host;
  }
};
}  // namespace

int main(int argc, char** argv) try {
  if (argc < 3 || argc > 5) return 2;
  const int width = argc >= 4 ? std::stoi(argv[3]) : 0;
  const int compare = argc == 5 ? std::stoi(argv[4]) : std::min(width, 4);
  auto valid = [](int n) { return n == 1 || n == 2 || n == 4 || n == 8 || n == 12; };
  if (argc >= 4 && (!valid(width) || !valid(compare) || width % compare)) return 2;
  const int lanes = width ? width : 4;
  bm_handle_t h;
  check(bm_dev_request(&h, 0) == BM_SUCCESS);
  std::mt19937 rng(3532);
  Words x(lanes * kMaxRows * kHidden);
  for (auto& v : x) v = (rng() & 0x8000) | (0x3c00 + rng() % 1024);
  std::vector<Words> weights;
  for (int i = 0; i < lanes; ++i) {
    for (int j = 0; j < 3; ++j) {
      Words w(512 * 1024 / 2);
      std::generate(w.begin(), w.end(), [&]() { return uint16_t(rng()); });
      weights.push_back(std::move(w));
    }
    Words scales(3 * 16384);
    for (size_t j = 0; j < scales.size(); j += 2) {
      scales[j] = 0x4100;
      scales[j + 1] = 0x3b00 + (rng() & 127);
    }
    weights.push_back(std::move(scales));
  }
  size_t errors = 0;
  const std::vector<int> widths = width ? std::vector<int>{width} : std::vector<int>{1, 2, 4};
  for (int n : widths) {
    Model ref(h, argv[1], width ? compare : n), candidate(h, argv[2], n);
    auto ref_sizes = ref.sizes();
    check(std::is_sorted(ref_sizes.begin(), ref_sizes.end()) && !candidate.sizes().empty());
    for (int m : candidate.sizes()) {
      auto pos = std::lower_bound(ref_sizes.begin(), ref_sizes.end(), m);
      check(pos != ref_sizes.end() && m > 0 && m <= kMaxRows);
      int pad = *pos;
      double us, original = 0;
      Words y = candidate.run(m, 0, x, weights, &us);
      size_t diff = 0, bad = 0;
      for (int k = 0; k < n; k += ref.count) {
        double part;
        auto expected = ref.run(pad, k, x, weights, &part);
        original += part;
        for (int j = 0; j < ref.count; ++j) {
          for (int c = 0; c < m * kHidden; ++c) {
            uint16_t actual = y[(k + j) * m * kHidden + c];
            diff += expected[j * pad * kHidden + c] != actual;
            bad += (actual & 0x7f80) == 0x7f80;
          }
        }
      }
      std::printf("width=%d rows=%d padded=%d diff=%zu/%zu nonfinite=%zu us=%.2f/%.2f\n", n, m, pad, diff,
                  y.size(), bad, original, us);
      std::fflush(stdout);
      errors += diff + bad;
    }
  }
  bm_dev_free(h);
  return errors != 0;
} catch (const std::exception& e) {
  std::fprintf(stderr, "%s\n", e.what());
  return 2;
}
