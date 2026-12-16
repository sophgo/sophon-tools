// Exercise the same load / submit / wait path as the native engines.
#include "fake_bm.h"
#include "cv84x6_device.h"
#include "cv84x6_lm_head.h"

#include <cassert>
#include <cstdio>

using cv84x6::LaunchPlan;
using cv84x6::resident_handle;
using cv84x6::valid_lm_head;

namespace {
void reject_invalid_placements() {
  LaunchPlan p;
  const int valid[] = {2, 3};
  assert(!p.configure(nullptr, 1));
  assert(!p.configure(valid, 0));
  assert(!p.configure(valid, -1));
  assert(!p.configure(valid, 2, 1));
  assert(!p.configure(nullptr, 0, 3));
  assert(!p.configure(nullptr, 0, -1));
  for (const std::vector<int>& ids : std::vector<std::vector<int>>{
           {-1}, {4}, {1, 1}, {0, 2}, {2, 1}, {0, 1, 2}, {0, 1, 2, 3, 4}})
    assert(!p.configure(ids.data(), static_cast<int>(ids.size())));
  assert(p.configure(valid, 2, 2));
  fake_bm::reject_affinity = true;
  assert(!resident_handle(0, p));
  fake_bm::reject_affinity = false;
  assert(resident_handle(0, p));
  assert(resident_handle(0, p));
  assert(fake_bm::affinity.size() == 2);  // failed bind wasn't cached
  const int other = 3;
  assert(p.configure(&other, 1));
  assert(resident_handle(0, p));
  assert(fake_bm::affinity.size() == 3);
  assert(fake_bm::affinity.back() == std::make_pair(3, 1));
}

void check_legacy_ocr_lookup() {
  fake_bm::reset();
  fake_bm::FakeNet text, lookup;
  text.name = "dec0";
  lookup.name = "embedding";
  lookup.info.core_num = 1;
  lookup.info.input_num = 1;
  lookup.info.stage_num = 2;
  bm_shape_t ids[] = {fake_bm::shape2(1, 1), fake_bm::shape2(1, 2048)};
  bm_stage_info_t stages[2]{};
  for (int i = 0; i < 2; ++i) stages[i].input_shapes = &ids[i];
  lookup.info.stages = stages;
  fake_bm::nets = {&lookup, &text};
  void* rt = bmrt_create(nullptr);
  const int group[] = {0, 1, 2, 3};
  LaunchPlan p;
  assert(p.configure(group, 4));
  assert(!p.inspect(rt));
  assert(!p.inspect(rt, LaunchPlan::Legacy::Vision));
  assert(p.inspect(rt, LaunchPlan::Legacy::OcrLookup));
  auto launch = [&](int n) {
    bm_tensor_t in{};
    in.shape = fake_bm::shape2(1, n);
    return p.launch(rt, "embedding", &in, 1, nullptr, 0, true, true);
  };
  assert(launch(1) && fake_bm::core_lists.back() == std::vector<int>{0});
  assert(launch(2048) && fake_bm::core_lists.back() == std::vector<int>(group, group + 4));
  assert(!launch(1024));
  ids[1].dims[1] = 512;
  assert(!p.inspect(rt, LaunchPlan::Legacy::OcrLookup));
  bmrt_destroy(rt);
}

void check_graph_group(int cores) {
  fake_bm::reset();
  fake_bm::FakeNet text, scalar, wide;
  text.name = "decode";
  text.info.core_num = cores;
  scalar.name = "qwen4_vision_stem";
  scalar.info.core_num = 1;
  wide.name = "qwen4_vision_merger";
  wide.info.core_num = cores;
  wide.info.name = wide.name.c_str();
  wide.info.stages = &wide.stage;
  fake_bm::nets = {&scalar, &text, &wide};
  void* rt = bmrt_create(nullptr);
  auto visit = [](const char*, const bm_net_info_t*) {};
  LaunchPlan p;
  assert(p.configure(nullptr, 0));
  assert(p.inspect(rt) == (cores == 1));
  assert(p.inspect(rt, visit, LaunchPlan::Legacy::Vision) && p.cores() == cores);
  assert(p.bind(nullptr) && fake_bm::affinity.empty());
  auto launch = [&](const char* name) {
    return p.launch(rt, name, nullptr, 0, nullptr, 0, true, false);
  };
  // The driver may put successive unbound submissions on disjoint
  // physical groups. Only a full-width graph always gets the same group.
  assert(launch("decode"));
  assert(fake_bm::pending == (cores == 4 ? 1 : 0));
  assert(fake_bm::syncs == (cores == 4 ? 0 : 1));
  assert(p.sync(nullptr) == BM_SUCCESS);
  if (cores < 4) {
    fake_bm::fail_sync = true;
    assert(!launch("decode"));
    const int waits = fake_bm::syncs;
    fake_bm::fail_launch = true;
    assert(!launch("decode") && fake_bm::syncs == waits);
    fake_bm::fail_launch = false;
  }
  assert(fake_bm::core_lists.empty() && fake_bm::sync_cores.empty());

  std::vector<int> ids;
  for (int id = 4 - cores; id < 4; ++id) ids.push_back(id);
  auto copy = ids;
  assert(p.configure(copy.data(), cores, cores));
  copy[0] = -1;
  assert(p.bind(nullptr));
  assert(fake_bm::affinity.back() == std::make_pair(ids[0], cores));
  assert(p.inspect(rt, visit, LaunchPlan::Legacy::Vision));
  assert(launch("decode") && fake_bm::core_lists.back() == ids);
  assert(fake_bm::pending == 1);  // Fixed ranges retain burst submission.
  assert(launch(scalar.name.c_str()));
  assert(fake_bm::core_lists.back() == std::vector<int>{ids.front()});
  assert(launch(wide.name.c_str()) && fake_bm::core_lists.back() == ids);
  assert(p.sync(nullptr) == BM_SUCCESS);
  assert(fake_bm::sync_cores == std::vector<int>{ids.front()});
  assert(p.launch_host(rt, &wide.info, nullptr, nullptr, nullptr));
  assert(fake_bm::core_lists.back() == ids);
  fake_bm::fail_launch = true;
  assert(!launch("decode"));
  fake_bm::fail_sync = true;
  assert(p.sync(nullptr) == BM_ERR_TIMEOUT);

  assert(p.configure(nullptr, 0, cores == 4 ? 2 : 4));
  assert(!p.inspect(rt, visit, LaunchPlan::Legacy::Vision));
  assert(p.configure(nullptr, 0));
  scalar.name = "unrelated";
  assert(p.inspect(rt, visit, LaunchPlan::Legacy::Vision) == (cores == 1));
  for (int bad : {0, 3, 5}) {
    text.info.core_num = bad;
    assert(!p.inspect(rt, visit, LaunchPlan::Legacy::Vision));
  }
  fake_bm::nets.clear();
  assert(!p.inspect(rt, visit, LaunchPlan::Legacy::Vision));
  bmrt_destroy(rt);
}

void check_head(int cores, int batch) {
  fake_bm::FakeNet net;
  auto& info = net.info;
  info.core_num = cores;
  info.input_num = info.stage_num = 1;
  info.output_num = cores + 2;
  info.stages = &net.stage;
  net.in_dt = {BM_BFLOAT16};
  net.in_shape = {fake_bm::shape3(batch, 1, 128)};
  net.out_dt.assign(cores, BM_BFLOAT16);
  net.out_dt.insert(net.out_dt.end(), {BM_FLOAT32, BM_INT32});
  net.out_shape.assign(cores, fake_bm::shape2(batch, 4096 / cores));
  net.out_shape.insert(net.out_shape.end(), 2, fake_bm::shape2(batch, cores));
  info.input_dtypes = net.in_dt.data();
  info.output_dtypes = net.out_dt.data();
  net.stage.input_shapes = net.in_shape.data();
  net.stage.output_shapes = net.out_shape.data();
  auto valid = [&] { return valid_lm_head(&info, batch, 128); };
  assert(valid());
  net.out_shape.back().dims[1]++;
  assert(!valid());
  net.out_shape.back().dims[1]--;
  net.out_dt[cores - 1] = BM_INT32;
  assert(!valid());
  net.out_dt[cores - 1] = BM_BFLOAT16;
  info.output_num = cores;
  assert(!valid());
  assert(valid_lm_head(&info, batch, 128, 4096 / cores, true));
  net.out_shape[0].dims[1] = -1;
  assert(!valid_lm_head(&info, batch, 128, 4096 / cores, true));
}
}  // namespace

int main() {
  reject_invalid_placements();
  check_legacy_ocr_lookup();
  for (int cores : {1, 2, 4}) {
    check_graph_group(cores);
    for (int batch : {1, 2, 4, 8}) check_head(cores, batch);
  }
  std::puts("CV84X6 load, physical affinity, mixed ViT, sync and LM head tests passed");
}
