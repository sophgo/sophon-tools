#include "fake_bm.h"
#include "vl_engine.h"
#include <cassert>
#include <memory>

using namespace fake_bm;
using Shapes = std::vector<bm_shape_t>;

struct Graph : FakeNet {
  std::vector<bm_stage_info_t> stages;
  std::vector<Shapes> inputs, outputs;

  explicit Graph(const std::string& key) {
    name = key;
    info.name = name.c_str();
    info.addr_mode = ADDR_MODE_IO_TAG;
    nets.push_back(this);
  }

  void add(Shapes a, Shapes b, bm_data_type_t in_type = BM_BFLOAT16,
           bm_data_type_t out_type = BM_BFLOAT16) {
    in_dt.assign(a.size(), in_type);
    out_dt.assign(b.size(), out_type);
    inputs.push_back(std::move(a));
    outputs.push_back(std::move(b));
    stages.emplace_back();
    stages.back().input_shapes = inputs.back().data();
    stages.back().output_shapes = outputs.back().data();
    info.input_num = in_dt.size();
    info.output_num = out_dt.size();
    info.input_dtypes = in_dt.data();
    info.output_dtypes = out_dt.data();
    info.stage_num = stages.size();
    info.stages = stages.data();
  }
};

int main() {
  reset();
  std::vector<std::unique_ptr<Graph>> graphs;
  auto make = [&](std::string name) {
    graphs.emplace_back(new Graph(name));
    return graphs.back().get();
  };
  auto* emb = make("embedding");
  for (int n : {2048, 1}) emb->add({shape2(1, n)}, {shape3(1, n, 1024)}, BM_INT32);
  auto* vit = make("vit");
  for (int n : {3136, 1024, 1600}) {
    bm_shape_t pos{};
    pos.num_dims = 1;
    pos.dims[0] = n;
    vit->add({shape2(n, 588), pos}, {shape2(n/4, 1024)}, BM_FLOAT32);
  }
  vit->in_dt[1] = BM_INT32;
  make("lm_head")->add({shape2(1, 1024)}, {shape2(1, 1)}, BM_BFLOAT16, BM_INT32);
  for (int i = 0; i < 9; ++i) {
    for (bool decode : {true, false}) {
      auto* g = make((decode ? "dec" : "pf") + std::to_string(i));
      for (int w : (decode ? std::vector<int>{2048, 768, 1280, 512, 1024, 1792, 1536}
                          : std::vector<int>{2048, 896, 512, 320})) {
        int n = decode ? 1 : w;
        Shapes in = {shape3(1, n, 1024), shape4(1,n,1,128),
                     shape4(1,n,1,128), shape4(1,1,n,w)};
        Shapes out = {in[0]};
        for (int j = 0; j < 4; ++j) {
          if (decode) in.push_back(shape4(1,w-1,4,128));
          out.push_back(shape4(1,n,4,128));
        }
        g->add(in, out);
      }
    }
  }
  {
    cv84x6::VlEngine e;
    assert(e.load("test", 0));
    assert(e.step() < 0);
    std::vector<int> ids(2048, 123);
    std::vector<float> pixels(1024 * 588);
    assert(!e.prefill(ids.data(), 300, -1, 32, 32, pixels.data()));
    assert(!e.prefill(ids.data(), 300, 5, 16, 64, pixels.data()));
    for (int n : {511, 512, 310, 768, 1023, 1024, 1279, 1280, 1536, 1792, 2046}) {
      assert(e.prefill(ids.data(), n, 8, 32, 32, pixels.data()));
      assert(launches[launches.size()-2].in_dims[0][1] == (n <= 320 ? 320 : n <= 512 ? 512 : n <= 896 ? 896 : 2048));
      assert(e.step() >= 0);
      assert(e.step() >= 0);
      const auto& dec = launches[launches.size()-2];
      assert(dec.net == "dec8");
      assert(dec.in_dims[4][1] == (n < 512 ? 511 : (n/256+1)*256-1));
      assert(dec.out_addrs[1] == dec.in_addrs[4] + n*1024);
    }
  }
  vit->info.output_dtypes[0] = BM_FLOAT32;
  cv84x6::VlEngine bad;
  assert(!bad.load("test", 0));
  auto* rec = make("rec");
  for (int b : {4, 16, 8, 1})
    for (int w : {640, 320, 1600})
      rec->add({shape4(b, 3, 48, w)}, {shape2(b, w/8), shape2(b, w/8)}, BM_FLOAT32, BM_FLOAT32);
  const char* err = nullptr;
  auto handle = cv_ocr_rec_open("model", 0, &err);
  assert(handle);
  std::vector<float> pixels(4*3*48*320), ids(4*40), scores(4*40);
  assert(cv_ocr_rec_run(handle, 3, 320, pixels.data(), ids.data(), scores.data(), &err) < 0);
  assert(err);
  assert(cv_ocr_rec_run(handle, 4, 320, pixels.data(), ids.data(), scores.data(), &err) == 0);
  assert(launches.back().net == "rec" && launches.back().in_dims[0][0] == 4);
  cv_ocr_rec_close(handle);
  nets.clear();
}
