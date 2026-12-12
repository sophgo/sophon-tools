// Compile against the same fake_bm as test_vl_embed_engine.cpp.
#include "fake_bm.h"
#include "../../native/src/rerank_engine_io.h"
#include <cassert>
#include <memory>
#include <fstream>
#include <unistd.h>

namespace r = cv84x6::retrieval;

template <class F>
void rejected(F fn) {
  bool caught = false;
  try { fn(); } catch (const std::exception&) { caught = true; }
  assert(caught);
}


extern "C" {
void* cv_rr3_open(const char*, int, const char**);
void cv_rr3_close(void*);
int cv_rr3_batch(void*, const int32_t* const*, const int*, int, float*, const char**);
int cv_rr3_fault(void*);
}

// Stage storage stays live for the entire C API test. No runtime-owned
// stage addresses are assigned. IO_TAG must use the caller's buffers.
struct RankGraph : fake_bm::FakeNet {
  bm_stage_info_t stages[6]{};

  RankGraph(int b, int group) {
    using namespace fake_bm;
    name = "rerank_b" + std::to_string(b) + "_" + std::to_string(group);
    in_dt.assign(4, BM_BFLOAT16);
    if (group == 3) in_dt.push_back(BM_INT32);
    out_dt = {BM_BFLOAT16};
    for (int n = 128; n <= (b == 1 ? 4096 : 512); n *= 2) {
      auto x = shape3(b, n, 1024), rope = shape4(1, b*n, 1, 128);
      in_shape.insert(in_shape.end(), {x, rope, rope, shape4(b, 1, n, n)});
      if (group == 3) {
        bm_shape_t rows{};
        rows.num_dims = 1;
        rows.dims[0] = b;
        in_shape.push_back(rows);
      }
      out_shape.push_back(group == 3 ? shape3(1, b, 2) : x);
    }
    for (size_t i = 0; i < out_shape.size(); ++i) {
      stages[i].input_shapes = &in_shape[i*in_dt.size()];
      stages[i].output_shapes = &out_shape[i];
    }
    info.name = name.c_str();
    info.input_num = in_dt.size();
    info.output_num = 1;
    info.input_dtypes = in_dt.data();
    info.output_dtypes = out_dt.data();
    info.addr_mode = ADDR_MODE_IO_TAG;
    info.stages = stages;
    info.stage_num = out_shape.size();
    nets.push_back(this);
  }
};

void check_session(const std::string& root) {
  using namespace fake_bm;
  reset();
  const auto tokens = root + "tokens.bf16";
  std::ofstream(tokens).close();
  assert(!truncate(tokens.c_str(), 151669L * 1024 * 2));
  std::vector<std::unique_ptr<RankGraph>> graphs;
  for (int b : {1, 4, 8})
    for (int i = 0; i < 4; ++i)
      graphs.emplace_back(std::make_unique<RankGraph>(b, i));
  const char* err = nullptr;
  const auto path = root + "test.bmodel";
  poison_alloc_u16 = 0x7fc0;
  void* session = cv_rr3_open(path.c_str(), 0, &err);
  assert(session && !err);
  on_launch = [](const char*, const bm_tensor_t* in, int num, bm_tensor_t* out, int) {
    if (num != 5) return;
    const auto& x = in[0].shape;
    const auto* rows = static_cast<int*>(host_ptr(in[4].device_mem.u.device.device_addr));
    auto* scores = static_cast<uint16_t*>(host_ptr(out[0].device_mem.u.device.device_addr));
    for (int j = 0; j < x.dims[0]; ++j) {
      scores[j*2] = 0;
      scores[j*2+1] = r::rounded(float(rows[j]+1-j*x.dims[1]));
    }
  };
  int32_t ids[129]{};
  const int32_t* rows[] = {ids, ids, ids, ids, ids};
  int lengths[] = {129, 5, 7, 3, 12};
  float scores[5]{};
  auto infer = [&]{return cv_rr3_batch(session, rows, lengths, 5, scores, &err);};
  ids[0] = -1;
  assert(infer() && !cv_rr3_fault(session) && launches.empty());
  ids[0] = 0;
  assert(!infer());
  assert(launches.size() == 8 && !overlap_launches && !pending);
  for (int i = 0; i < 5; ++i) assert(scores[i] == lengths[i]);
  fail_sync = true;
  assert(infer() && cv_rr3_fault(session));
  const auto submitted = launches.size();
  assert(infer() && launches.size() == submitted);
  cv_rr3_close(session);
  assert(active_allocs.empty());
  nets.clear();
  reset();
  assert(!unlink(tokens.c_str()));
}

int main() {
  // Bucket boundaries, stable document scatter and flattened pooling indices.
  const int sizes[] = {129, 128, 21, 127, 3, 4096, 257};
  auto batches = r::plan(sizes, 7);
  assert(batches.size() == 4);
  assert(batches[0].length == 128);
  assert((batches[0].rows == std::vector<int>{1, 2, 3, 4}));
  assert((batches[0].last(sizes) == std::vector<int32_t>{127, 148, 382, 386}));
  assert(batches[1].length == 256 && batches[1].rows[0] == 0);
  assert(batches[2].length == 512 && batches[2].rows[0] == 6);
  assert(batches[3].length == 4096 && batches[3].rows[0] == 5);
  std::vector<int> same(13, 250);
  auto multi = r::plan(same.data(), same.size());
  assert(multi.size() == 3 && multi[0].rows.size() == 8 && multi[1].rows.size() == 4);
  same[12] = 4097;
  rejected([&]{ r::plan(same.data(), same.size()); });
  same[12] = 0;
  rejected([&]{ r::plan(same.data(), same.size()); });
  rejected([&]{ r::plan(nullptr, 1); });
  assert(r::margin(0x4000, 0x4040) == 1);
  assert(r::encode16(1.f, BM_BFLOAT16) == 0x3f80);
  assert(r::encode16(1.f, BM_FLOAT16) == 0x3c00);
  assert(r::encode16(-10000.f, BM_FLOAT16) == 0xf0e2);
  rejected([]{ r::encode16(1.f, BM_INT32); });
  rejected([]{ r::margin(0x7fc0, 0); });

  // Independent lookup from a real read-only file, with dirty tail bytes.
  char dir[] = "./retrieval-XXXXXX";
  assert(mkdtemp(dir));
  const std::string prefix = std::string(dir) + "/";
  const uint16_t data[] = {4, 5, 6, 7};
  std::ofstream(prefix+"tokens.bf16", std::ios::binary).write(
      reinterpret_cast<const char*>(data), sizeof(data));
  rejected([&]{ r::Table table(prefix+"test.bmodel", 3, 2); });
  r::Table table(prefix+"test.bmodel", 2, 2);
  std::vector<uint16_t> out(6, 0x7fc0);
  int32_t ids[] = {1, 0};
  table.lookup(ids, 2, 3, out.data());
  assert((out == std::vector<uint16_t>{6, 7, 4, 5, 0, 0}));
  ids[1] = 2;
  rejected([&]{ table.lookup(ids, 2, 3, out.data()); });
  assert(unlink((prefix+"tokens.bf16").c_str()) == 0 && rmdir(dir) == 0);

  using namespace fake_bm;
  // A shape match alone must not accept an output whose dtype has changed.
  FakeNet graph;
  graph.name = "unit";
  graph.in_shape = {shape3(1, 2, 4)};
  graph.out_shape = {shape3(1, 1, 2)};
  graph.in_dt = {BM_BFLOAT16};
  graph.out_dt = {BM_INT32};
  graph.info.name = graph.name.c_str();
  graph.info.input_num = graph.info.output_num = graph.info.stage_num = 1;
  graph.info.addr_mode = ADDR_MODE_IO_TAG;
  graph.info.input_dtypes = graph.in_dt.data();
  graph.info.output_dtypes = graph.out_dt.data();
  graph.stage.input_shapes = graph.in_shape.data();
  graph.stage.output_shapes = graph.out_shape.data();
  graph.info.stages = &graph.stage;
  nets.push_back(&graph);
  auto resolve = [&]{return r::resolve(nullptr, "unit", {{BM_BFLOAT16, {1, 2, 4}}},
                                       {BM_BFLOAT16, {1, 1, 2}});};
  rejected(resolve);
  graph.out_dt[0] = BM_BFLOAT16;
  assert(resolve().net == &graph.info);
  graph.info.is_dynamic = true;
  rejected(resolve);
  nets.clear();
  char runtime[] = "./batch-XXXXXX";
  assert(mkdtemp(runtime));
  check_session(std::string(runtime)+"/");
  assert(!rmdir(runtime));
  puts("retrieval batch, table, graph and score checks passed");
}
