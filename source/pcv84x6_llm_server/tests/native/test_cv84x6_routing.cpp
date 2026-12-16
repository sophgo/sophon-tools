// CPU reference for the shared prefill planner, stable expert permutation
// and cross-wave BF16 reduction. No runtime or board is needed.
#include "cv84x6_expert_plan.h"
#include "cv84x6_expert_routing.h"
#include "qwen4_expert.hpp"
#include "cv84x6_prefill.h"

#include <cassert>
#include <cstdio>

namespace {
using cv84x6::emw8::f32_to_bf16;
using cv84x6::shifted::plan_chunks;

struct Pool {
  int calls = 0;
  template <class F>
  void run_n(int threads, F fn) {
    ++calls;
    for (int i = threads - 1; i >= 0; --i) fn(i, threads);
  }
};

struct Slice {
  int hit_off, valid_rows, slot_off;
};

struct Wave {
  int valid_rows;
  std::vector<Slice> slices;
};

void check_split_reduction() {
  cv84x6::ExpertRouting<3, 2> routing;
  Pool pool;
  const int32_t ids[] = {2, 1, 2, -1, 3, -1};
  const float weights[] = {0.75f, 0.25f, 0.5f, 0, 1, 0};
  const int* hits = routing.group(3, ids, weights, true, false, true);
  assert(routing.empty(2) && !routing.empty(1));
  assert(routing.count[1] == 1 && routing.count[2] == 2);
  assert(routing.offset[1] == 0 && routing.offset[2] == 1);
  assert(hits[0] == 0 && hits[1] == 0 && hits[2] == 1);
  float acc[3 * 16]{};
  uint16_t src[3 * 16]{}, out[3 * 16]{};
  for (int h = 0; h < 16; ++h) {
    src[h] = f32_to_bf16(4);
    src[16 + h] = f32_to_bf16(8);
    src[32 + h] = f32_to_bf16(6);
  }
  const Wave first{1, {{0, 1, 1}}}, last{2, {{1, 2, 0}}};
  assert(routing.reduce<16>(first, 3, src, acc, out, pool, 2));
  for (int i = 0; i < 16; ++i) assert(acc[i] == 2 && out[i] == 0);
  assert(routing.reduce<16>(last, 3, src, acc, out, pool, 2));
  for (int i = 0; i < 16; ++i) {
    assert(out[i] == f32_to_bf16(5));
    assert(out[16 + i] == f32_to_bf16(4));
    assert(out[32 + i] == 0);
  }
  assert(!routing.reduce<16>(last, 3, src, acc, out, pool, 2));  // already consumed
  assert(pool.calls == 0);
}

void check_dtypes_and_reuse() {
  cv84x6::ExpertRouting<3, 2> routing;
  routing.reserve(64, 128);
  Pool pool;
  constexpr int rows = 37;
  float acc[rows * 16]{}, fp32[rows * 2]{};
  uint16_t src[2 * rows * 16]{}, out[rows * 16]{}, bf16[rows * 2]{}, weights[rows * 2]{};
  for (int t = 0; t < rows; ++t) {
    fp32[2 * t] = 1.9f;
    bf16[2 * t] = f32_to_bf16(2);
    weights[2 * t] = f32_to_bf16(0.5f);
    weights[2 * t + 1] = f32_to_bf16(0.25f);
    for (int h = 0; h < 16; ++h) {
      src[t * 16 + h] = f32_to_bf16(2 * t);
      src[(rows + t) * 16 + h] = f32_to_bf16(4);
    }
  }
  for (bool floats : {true, false}) {
    const void* ids = floats ? static_cast<const void*>(fp32) : bf16;
    const auto* hits = routing.group(rows, ids, weights, false, floats, false);
    assert(routing.count[0] == rows && routing.count[2] == rows);
    for (int i = 0; i < 2 * rows; ++i) assert(hits[i] == i % rows);
    const Wave reverse{2 * rows, {{rows, rows, 0}, {0, rows, rows}}};
    assert(routing.reduce<16>(reverse, rows, src, acc, out, pool, 4));
    for (int i = 0; i < rows * 16; ++i) assert(out[i] == f32_to_bf16(i / 16 + 1));
  }
  assert(pool.calls == 2);
}

void check_chunk_planner() {
  const std::vector<int> lengths = {4, 16, 64};
  auto fits = [](int pos, int valid, int) { return pos + valid <= 79; };
  assert(plan_chunks(lengths, 3, 0, true, fits).empty());
  const auto padded = plan_chunks(lengths, 79, 0, true, fits);
  assert(padded.size() == 2 && padded[0].valid_L == 64);
  assert(padded[1].valid_L == 12 && padded[1].pad_L == 16);
  const auto unpadded = plan_chunks(lengths, 79, 0, false, fits);
  assert(unpadded.size() == 4);
  for (const auto& chunk : unpadded) assert(chunk.pad_L == chunk.valid_L);
  const auto fallback = plan_chunks(lengths, 20, 70, true, fits);
  assert(fallback.size() == 2 && fallback[0].valid_L == 4 && fallback[1].valid_L == 4);
  assert(plan_chunks(lengths, 16, 79, true, fits).empty());
}
void check_stage_index() {
  using namespace cv84x6::experts;
  ExpertStages sizes;
  sizes[1] = {1, 4, 8, 16, 64, 128, 256, 512, 1024, 2048};
  sizes[2] = {4, 16, 64, 512};
  sizes[4] = {4, 16, 32, 128};
  sizes[12] = {1, 8, 64};
  StageIndex index;
  index.build(sizes);
  const StageIndex reference;
  for (int w = 1; w <= kMaxExpertGroup; ++w) {
    for (int m = 1; m <= 2049; ++m)
      assert(index.find(sizes, w, m) == reference.find(sizes, w, m));
  }
  std::vector<ExpSlice> slices;
  for (int t = 0; t < 256; ++t)
    slices.push_back({t, t * 4, 1 + ((t * 137) % 70), 0});
  auto compare = [](const auto& a, const auto& b) {
    assert(!a.empty() && a.size() == b.size());
    for (size_t i = 0; i < a.size(); ++i) {
      assert(a[i].width == b[i].width && a[i].stage == b[i].stage && a[i].cost == b[i].cost);
    }
  };
  compare(expert_cuts(slices, sizes), expert_cuts(slices, sizes, index));
  for (int bank : {256, 1024, 8192}) {
    for (int launch : {0, 320, 8192}) {
      compare(cv84x6::q4expert::plan(slices, sizes, bank, launch),
              cv84x6::q4expert::plan(slices, sizes, bank, launch, index));
    }
  }

  // A two-way-only QSA bank can span an unrepresentable one-slice suffix.
  // It still has to fit in the bank. The MoE planner needs every suffix.
  sizes = {};
  sizes[2] = {16};
  index.build(sizes);
  assert(index.find(sizes, 1, 1) == -1);
  slices.assign(2, ExpSlice{0, 0, 3, 0});
  assert(expert_cuts(slices, sizes, index).empty());
  assert(cv84x6::q4expert::plan(slices, sizes, 31, 320, index).empty());
  auto cuts = cv84x6::q4expert::plan(slices, sizes, 32, 320, index);
  assert(cuts.size() == 3 && cuts.front().width == 2 && cuts.front().cost == 352);
}
}  // namespace

int main() {
  check_stage_index();
  check_chunk_planner();
  check_split_reduction();
  check_dtypes_and_reuse();
  std::puts("test_cv84x6_routing: passed");
}
