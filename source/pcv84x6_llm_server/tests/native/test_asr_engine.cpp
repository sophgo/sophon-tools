// Exercise the static ASR ABI with real engine code and observable fake ION.
#include <array>
#include <cassert>
#include <climits>
#include <deque>
#include <iostream>
#include <limits>

#include "asr_engine.h"
#include "fake_bm.h"

namespace {
using namespace fake_bm;
using Shapes = std::vector<bm_shape_t>;

struct Net {
  std::string name;
  std::vector<Shapes> in, out;
  std::vector<bm_stage_info_t> stages;
  FakeNet storage;

  void add(Shapes inputs, Shapes outputs) {
    in.push_back(std::move(inputs));
    out.push_back(std::move(outputs));
  }
  void bind(const std::string& id) {
    name = id;
    auto& n = storage;
    stages.resize(in.size());
    for (size_t i = 0; i < in.size(); ++i) {
      stages[i].input_shapes = in[i].data();
      stages[i].output_shapes = out[i].data();
    }
    n.in_dt.resize(in.front().size(), BM_BFLOAT16);
    n.out_dt.resize(out.front().size(), BM_BFLOAT16);
    if (name == "asr_embed") n.in_dt[0] = BM_INT32;
    if (name == "asr_conv") n.in_dt[0] = BM_FLOAT32;
    if (name == "asr_lm") {
      n.out_dt[n.out_dt.size() - 2] = BM_FLOAT32;
      n.out_dt.back() = BM_INT32;
    }
    n.name = name;
    n.info.name = n.name.c_str();
    n.info.input_num = static_cast<int>(n.in_dt.size());
    n.info.output_num = static_cast<int>(n.out_dt.size());
    n.info.input_dtypes = n.in_dt.data();
    n.info.output_dtypes = n.out_dt.data();
    n.info.addr_mode = ADDR_MODE_IO_TAG;
    n.info.core_num = 4;
    n.info.stage_num = static_cast<int>(in.size());
    n.info.stages = stages.data();
    nets.push_back(&n);
  }
};

struct Model {
  float values[4] = {1.f, 2.f, 3.f, 4.f};
  int32_t indices[4] = {2, 3, 4, 37752};
  std::deque<Net> graphs;
  Net& create() { return graphs.emplace_back(); }
  explicit Model(int cores = 4) {
    reset();
    poison_alloc_u16 = 0x7fc0;
    defer_device_writes = true;
    auto& conv = create();
    conv.add({shape4(4, 1, 128, 100)}, {shape3(1, 52, 896)});
    conv.bind("asr_conv");
    auto& audio = create();
    for (int n : {38, 5, 20, 30, 10}) {
      audio.add({shape3(1, n * 13, 896), shape4(1, 1, n * 13, n * 13)}, {shape3(1, n * 13, 1024)});
    }
    audio.bind("asr_audio");
    auto& embed = create();
    embed.add({shape2(1, 512)}, {shape3(1, 512, 1024)});
    constexpr unsigned bytes = 151936 * 1024 * 2;
    bm_coeff_info_t c{};
    c.device_mem = mem(alloc_addr(bytes), bytes);
    coeff_infos["asr_embed"] = {c};
    embed.bind("asr_embed");
    auto& lm = create();
    Shapes top(cores, shape2(1, 151936 / cores));
    top.insert(top.end(), 2, shape2(1, cores));
    lm.add({shape3(1, 1, 1024)}, top);
    on_launch = [this, cores](const char* graph, const bm_tensor_t*, int, bm_tensor_t* out, int count) {
      if (std::string(graph) != "asr_lm") return;
      const size_t bytes = size_t(cores) * 4;
      assert(count == cores + 2);
      assert(out[cores].device_mem.size == bytes && out[cores + 1].device_mem.size == bytes);
      for (int i = 0; i < count; ++i) assert((out[i].device_mem.u.device.device_addr & 4095) == 0);
      assert(device_write(out[cores].device_mem.u.device.device_addr,
                          reinterpret_cast<const unsigned char*>(values), bytes));
      assert(device_write(out[cores + 1].device_mem.u.device.device_addr,
                          reinterpret_cast<const unsigned char*>(indices), bytes));
    };
    lm.bind("asr_lm");
    for (int g = 0; g < 10; ++g) {
      const int count = g == 9 ? 2 : 6;
      for (bool decode : {true, false}) {
        auto& group = create();
        for (int size : decode ? std::array<int, 4>{1024, 512, 256, 768}
                               : std::array<int, 4>{512, 288, 96, 160}) {
          const int n = decode ? 1 : size;
          Shapes inputs{shape3(1, n, 1024), shape4(1, n, 1, 128), shape4(1, n, 1, 128),
                        shape4(1, 1, n, decode ? size + 1 : n)};
          Shapes outputs{inputs[0]};
          if (decode) inputs.insert(inputs.end(), count, shape4(1, size, 8, 128));
          outputs.insert(outputs.end(), count, shape4(1, n, 8, 128));
          group.add(inputs, outputs);
        }
        group.bind(std::string(decode ? "asr_dec" : "asr_pf") + std::to_string(g));
      }
    }
    for (auto& graph : graphs) graph.storage.info.core_num = cores;
  }
  ~Model() {
    on_launch = nullptr;
    nets.clear();
    assert(active_allocs.empty());
    assert(active_mmaps.empty());
    assert(pending == 0);
  }
};

void run() {
  Model model;
  cv84x6::AsrEngine e;
  assert(e.load("test", 0));
  assert(e.audio_length() == 100 && e.num_layers() == 28 && e.tokens_per_chunk() == 13);
  assert(e.seq_len() == 1024 && e.max_input_length() == 512);
  e.set_vocab(151936, 151645);
  std::vector<float> mel(38 * 12800);
  std::vector<int32_t> ids(512, 10);
  int32_t offsets[38];
  for (int i = 0; i < 38; ++i) offsets[i] = 9 + i * 13;
  assert(e.forward_next() < 0);
  assert(!e.forward_audio(mel.data(), 39, offsets));
  int32_t bad = INT_MAX;
  assert(!e.forward_audio(mel.data(), 1, &bad));
  assert(e.forward_first(&bad, 1) < 0);
  for (auto [seconds, bucket, pf, win] : std::vector<std::array<int, 4>>{{38, 38, 512, 512},
                                                                         {3, 5, 96, 256},
                                                                         {5, 5, 96, 256},
                                                                         {6, 10, 96, 256},
                                                                         {10, 10, 160, 256},
                                                                         {20, 20, 288, 512},
                                                                         {30, 30, 512, 512},
                                                                         {1, 5, 96, 256}}) {
    e.clear();
    const int before = launches_of("asr_conv");
    assert(e.forward_audio(mel.data(), seconds, offsets));
    assert(launches_of("asr_conv") - before == (seconds + 3) / 4);
    assert(last_launch_of("asr_audio")->in_dims[0][1] == bucket * 13);
    const int len = seconds * 13 + 15;
    int result = e.forward_first(ids.data(), len);
    assert(result == 151704);
    auto launches = launches_of("asr_embed");
    assert(last_launch_of("asr_pf0")->in_dims[0][1] == pf);
    auto key = last_launch_of("asr_pf0")->out_addrs[1];
    assert(e.forward_next() >= 0);
    auto* step = last_launch_of("asr_dec0");
    assert(launches_of("asr_embed") == launches);
    assert(step->in_addrs[0] ==
           coeff_infos["asr_embed"][0].device_mem.u.device.device_addr + result * 2048);
    assert(step->in_dims[4][1] == win && step->in_addrs[4] == key);
    assert(step->out_addrs[1] == key + len * 2048);
    assert(read_byte(key + win * 2048 - 1) == 0);
    assert(pending == 0);
  }
  e.clear();
  assert(e.forward_first(ids.data(), 256) >= 0);
  assert(e.forward_next() >= 0);
  assert(last_launch_of("asr_dec0")->in_dims[4][1] == 512);
  fail_launch = true;
  assert(e.forward_next() < 0);
  assert(e.forward_next() < 0);
}

void test_placement() {
  for (auto ids : {std::vector<int>{3}, std::vector<int>{2, 3}, std::vector<int>{0, 1, 2, 3}}) {
    const int size = int(ids.size());
    Model model(size);
    cv84x6::AsrEngine e;
    assert(e.load_with_cores("pinned", 0, {ids.data(), size, size}));
    assert(affinity.size() == 1 && affinity.front() == std::make_pair(ids.front(), size));
    int32_t prompt = 1;
    e.set_vocab(151936, 151645);
    int expected = (size - 1) * (151936 / size) + model.indices[size - 1];
    assert(e.forward_first(&prompt, 1) == expected);
    assert(e.forward_next() == expected);
    assert(!core_lists.empty() && core_lists.size() == launches.size());
    for (const auto& used : core_lists) assert(used == ids);
    assert(!sync_cores.empty());
    for (int id : sync_cores) assert(id == ids.front());
  }
}

void reject_malformed() {
  Model model;
  cv84x6::AsrEngine e;
  model.graphs[1].out[0][0].dims[2] = 2048;
  assert(!e.load("wrong output stride", 0));
}
void reject_bad_models() {
  Model model;
  for (int fault = 0; fault < 5; ++fault) {
    cv84x6::AsrEngine e;
    auto& lm = model.graphs[3];
    auto& table = coeff_infos["asr_embed"][0].device_mem;
    switch (fault) {
      case 0:
        lm.storage.info.core_num = 1;
        break;
      case 1:
        lm.out[0][4].dims[1] = 1;
        break;
      case 2:
        lm.storage.out_dt[5] = BM_FLOAT32;
        break;
      case 3:
        table.size--;
        break;
      case 4:
        model.graphs[0].storage.info.addr_mode = 0;
        break;
    }
    assert(!e.load("bad model", 0));
    lm.storage.info.core_num = 4;
    lm.out[0][4].dims[1] = 4;
    lm.storage.out_dt[5] = BM_INT32;
    if (fault == 3) table.size++;
  }
}

void reject_bad_candidates() {
  Model model;
  int32_t prompt = 1;
  for (int fault = 0; fault < 5; ++fault) {
    cv84x6::AsrEngine e;
    assert(e.load("test", 0));
    e.set_vocab(151705, 151645);
    model.values[0] = 4.f;
    assert(e.forward_first(&prompt, 1) == 2);  // tie goes to the first slab
    model.values[0] = 1.f;
    switch (fault) {
      case 0:
        model.indices[3] = 37984;
        break;
      case 1:
        model.indices[3] = -1;
        break;
      case 2:
        model.indices[3] = 37753;
        break;  // padded vocabulary
      case 3:
        model.values[0] = std::numeric_limits<float>::quiet_NaN();
        break;
      case 4:
        fail_sync = true;
        break;
    }
    assert(e.forward_next() < 0);
    assert(e.forward_first(&prompt, 1) < 0);
    model.indices[3] = 37752;
  }
}
}  // namespace

int main() {
  test_placement();
  run();
  reject_malformed();
  reject_bad_models();
  reject_bad_candidates();
  std::cout << "ASR static graph and ION tests passed\n";
}
