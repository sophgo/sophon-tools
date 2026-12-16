// BGE-Reranker-v2-M3 on CV84X6 -- pure bmrt, no sail, no pybind.
//
// Port of LLM-TPU models/Bge_Reranker_V2_M3/python_demo/chat.cpp, the file whose
// demo produces the 0.8429 / 0.0003 scores MYS-2551 measured on this board.
//
// Shape of the bmodel (XLM-R base encoder, static SEQLEN):
//   embedding   (input_ids[1,L] int32, position_ids[1,L] int32)
//                 -> hidden[1,L,H] f32
//   block_<i>   (hidden[1,L,H] bf16, additive_mask[1,1,1,L] bf16)
//                 -> hidden[1,L,H] f32
//   classifier  (hidden[1,L,H] bf16) -> logit[1,1] bf16
//
// The reference converts f32<->bf16 on the host around every layer, and this
// port keeps that: the fused graphs' declared dtypes differ from what the demo
// feeds them, and "fixing" the conversion is exactly the change that would make
// the scores disagree with the demo.

#include "cv84x6_device.h"
#include "aux_engine.h"
#include "rerank_engine_io.h"

#include <atomic>
#include <cstdio>
#include <memory>

#include "aux_common.h"
#include "bmlib_runtime.h"
#include "bmruntime_interface.h"

#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

namespace cv84x6 {

namespace {

constexpr int kNpuHeapMask = 3;

}  // namespace

struct RerankEngine::Impl {
  LaunchPlan plan_;
  bm_handle_t handle = nullptr;
  void* bmrt = nullptr;
  std::mutex mu;
  std::string last_error;

  const bm_net_info_t* net_embed = nullptr;
  const bm_net_info_t* net_classifier = nullptr;
  std::vector<const bm_net_info_t*> net_blocks;
  bm_device_mem_t bf16_buffer{};
  bool has_bf16_buffer = false;

  int seq_len = 0;
  int hidden_size = 0;
  int num_layers = 0;
  int hidden_bytes_bf16 = 0;

  bool fail(const std::string& msg) {
    last_error = msg;
    return false;
  }

  bool launch(const bm_net_info_t* net) {
    if (!net) return fail("null net");
    std::vector<bm_tensor_t> in(static_cast<size_t>(net->input_num));
    std::vector<bm_tensor_t> out(static_cast<size_t>(net->output_num));
    for (int i = 0; i < net->input_num; i++) {
      bmrt_tensor_with_device(&in[static_cast<size_t>(i)],
                              net->stages[0].input_mems[i], net->input_dtypes[i],
                              net->stages[0].input_shapes[i]);
    }
    for (int i = 0; i < net->output_num; i++) {
      bmrt_tensor_with_device(&out[static_cast<size_t>(i)],
                              net->stages[0].output_mems[i],
                              net->output_dtypes[i],
                              net->stages[0].output_shapes[i]);
    }
    if (!plan_.launch(bmrt, net->name, in.data(), net->input_num,
                               out.data(), net->output_num, true, false)) {
      return fail(std::string("launch failed: ") + net->name);
    }
    return true;
  }
};

RerankEngine::RerankEngine() : impl_(new Impl()) {}

RerankEngine::~RerankEngine() {
  if (!impl_) return;
  if (impl_->has_bf16_buffer && impl_->handle) {
    bm_free_device(impl_->handle, impl_->bf16_buffer);
  }
  if (impl_->bmrt) bmrt_destroy(impl_->bmrt);
  delete impl_;
}

int RerankEngine::seq_len() const { return impl_->seq_len; }
int RerankEngine::hidden_size() const { return impl_->hidden_size; }
std::string RerankEngine::last_error() const { return impl_->last_error; }

bool RerankEngine::load(const std::string& model_path, int dev_id) {
  return load_with_cores(model_path, dev_id, {});
}

bool RerankEngine::load_with_cores(const std::string& model_path, int dev_id, CoreOptions cores) {
  Impl& e = *impl_;
  if (!e.plan_.configure(cores)) return e.fail("invalid rerank core_list");
  e.handle = resident_handle(dev_id, e.plan_);
  if (!e.handle) return e.fail("cannot open rerank device");
  e.bmrt = bmrt_create(e.handle);
  if (!e.bmrt) return e.fail("bmrt_create failed");
  bmrt_set_flags(e.bmrt, BM_RUNTIME_SHARE_MEM);
  if (!bmrt_load_bmodel(e.bmrt, model_path.c_str())) {
    return e.fail("bmrt_load_bmodel failed (wrong chip or corrupt file?)");
  }
  if (!e.plan_.inspect(e.bmrt)) return e.fail("inconsistent BModel core count");

  e.net_embed = bmrt_get_network_info(e.bmrt, "embedding");
  if (!e.net_embed) return e.fail("bmodel has no 'embedding' graph");
  e.seq_len = e.net_embed->stages[0].input_shapes[0].dims[1];

  e.net_classifier = bmrt_get_network_info(e.bmrt, "classifier");
  if (!e.net_classifier) return e.fail("bmodel has no 'classifier' graph");

  const char** net_names = nullptr;
  const int num_nets = bmrt_get_network_number(e.bmrt);
  bmrt_get_network_names(e.bmrt, &net_names);
  auto exists = [&](const std::string& name) {
    for (int i = 0; i < num_nets; i++) {
      if (name == net_names[i]) return true;
    }
    return false;
  };
  for (int i = 0;; i++) {
    const std::string block = "block_" + std::to_string(i);
    if (!exists(block)) break;
    e.net_blocks.push_back(bmrt_get_network_info(e.bmrt, block.c_str()));
  }
  free(net_names);
  e.num_layers = static_cast<int>(e.net_blocks.size());
  if (e.num_layers == 0) return e.fail("bmodel has no block_<i> graphs");

  e.hidden_size = e.net_blocks[0]->stages[0].output_shapes[0].dims[2];
  e.hidden_bytes_bf16 = e.seq_len * e.hidden_size * 2;

  if (bm_malloc_device_byte_heap_mask(e.handle, &e.bf16_buffer, kNpuHeapMask,
                                      static_cast<size_t>(e.hidden_bytes_bf16)) !=
      BM_SUCCESS) {
    return e.fail("NPU heap exhausted allocating the bf16 buffer");
  }
  e.has_bf16_buffer = true;
  return true;
}

bool RerankEngine::forward(const int32_t* input_ids, const int32_t* position_ids,
                           const int32_t* attention_mask, float* out) {
  Impl& e = *impl_;
  std::lock_guard<std::mutex> guard(e.mu);
  if (!input_ids || !position_ids || !attention_mask || !out) {
    return e.fail("forward: null argument");
  }

  const size_t total = static_cast<size_t>(e.seq_len) * e.hidden_size;
  std::vector<float> hidden_f32(total);
  std::vector<uint16_t> hidden_bf16(total);

  // -- step 1: embedding ----------------------------------------------------
  bm_device_mem_t& embed_in0 = e.net_embed->stages[0].input_mems[0];
  bm_device_mem_t& embed_in1 = e.net_embed->stages[0].input_mems[1];
  bm_device_mem_t& embed_out = e.net_embed->stages[0].output_mems[0];
  bm_memset_device_ext(e.handle, &aux::kZero, 1, embed_in0);
  bm_memset_device_ext(e.handle, &aux::kZero, 1, embed_in1);
  // The reference copies only the first `token_length` ids and relies on the
  // two memsets above for the rest. Here the whole SEQLEN row is already
  // materialised by the caller (it is what the tokenizer padded to), so the
  // full row is copied -- same values, one round trip.
  if (bm_memcpy_s2d(e.handle, embed_in0, const_cast<int32_t*>(input_ids)) !=
      BM_SUCCESS) {
    return e.fail("copying input ids failed");
  }
  if (bm_memcpy_s2d(e.handle, embed_in1, const_cast<int32_t*>(position_ids)) !=
      BM_SUCCESS) {
    return e.fail("copying position ids failed");
  }
  if (!e.launch(e.net_embed)) return false;
  if (e.plan_.sync(e.handle) != BM_SUCCESS) return e.fail("bm_thread_sync failed");

  if (bm_memcpy_d2s(e.handle, hidden_f32.data(), embed_out) != BM_SUCCESS) {
    return e.fail("reading the embedding output failed");
  }
  aux::f32_to_bf16(hidden_f32.data(), hidden_bf16.data(),
                   static_cast<int>(total));
  if (bm_memcpy_s2d(e.handle, e.bf16_buffer, hidden_bf16.data()) != BM_SUCCESS) {
    return e.fail("staging hidden states failed");
  }

  // -- step 2: additive attention mask --------------------------------------
  // 0 for a real token, -10000 for padding; the block graphs take it per row.
  std::vector<uint16_t> additive_mask(static_cast<size_t>(e.seq_len), 0);
  const float neg = -10000.0f;
  uint16_t neg_bf16 = 0;
  aux::f32_to_bf16(&neg, &neg_bf16, 1);
  for (int i = 0; i < e.seq_len; i++) {
    additive_mask[static_cast<size_t>(i)] =
        attention_mask[i] == 0 ? neg_bf16 : 0;
  }

  // -- step 3: encoder blocks ----------------------------------------------
  for (int idx = 0; idx < e.num_layers; idx++) {
    const bm_net_info_t* block = e.net_blocks[static_cast<size_t>(idx)];
    if (bm_memcpy_d2d_byte(e.handle, block->stages[0].input_mems[0], 0,
                           e.bf16_buffer, 0,
                           static_cast<unsigned int>(e.hidden_bytes_bf16)) !=
        BM_SUCCESS) {
      return e.fail("copying hidden states into a block failed");
    }
    if (bm_memcpy_s2d(e.handle, block->stages[0].input_mems[1],
                      additive_mask.data()) != BM_SUCCESS) {
      return e.fail("copying the attention mask failed");
    }
    if (!e.launch(block)) return false;
    if (e.plan_.sync(e.handle) != BM_SUCCESS) return e.fail("bm_thread_sync failed");

    if (bm_memcpy_d2s(e.handle, hidden_f32.data(),
                      block->stages[0].output_mems[0]) != BM_SUCCESS) {
      return e.fail("reading a block output failed");
    }
    aux::f32_to_bf16(hidden_f32.data(), hidden_bf16.data(),
                     static_cast<int>(total));
    if (bm_memcpy_s2d(e.handle, e.bf16_buffer, hidden_bf16.data()) != BM_SUCCESS) {
      return e.fail("staging hidden states failed");
    }
  }

  // -- step 4: classifier ---------------------------------------------------
  if (bm_memcpy_d2d_byte(e.handle, e.net_classifier->stages[0].input_mems[0], 0,
                         e.bf16_buffer, 0,
                         static_cast<unsigned int>(e.hidden_bytes_bf16)) !=
      BM_SUCCESS) {
    return e.fail("copying hidden states into the classifier failed");
  }
  if (!e.launch(e.net_classifier)) return false;
  if (e.plan_.sync(e.handle) != BM_SUCCESS) return e.fail("bm_thread_sync failed");

  uint16_t logit_bf16 = 0;
  if (bm_memcpy_d2s_partial(e.handle, &logit_bf16,
                            e.net_classifier->stages[0].output_mems[0],
                            sizeof(logit_bf16)) != BM_SUCCESS) {
    return e.fail("reading the classifier output failed");
  }
  *out = aux::bf16_to_f32(logit_bf16);
  return true;
}

}  // namespace cv84x6

namespace cv84x6::retrieval {
namespace {

struct RankSession {
  LaunchPlan plan_;
  bm_handle_t handle = nullptr;
  void* rt = nullptr;
  std::mutex mutex;
  std::atomic<bool> fault{false};
  std::unique_ptr<Inputs> io;
  std::unique_ptr<Buffer> last_rows;
  std::map<std::pair<int,int>, std::vector<Graph>> stages;

  ~RankSession() {
    if (handle) plan_.sync(handle);
    last_rows.reset();
    io.reset();
    if (rt) {
      try { bmrt_destroy(rt); } catch (...) {}
    }
  }

  void load(const char* path, int id, CoreOptions cores) {
    require(path && *path, "empty model path");
    require(plan_.configure(cores), "invalid retrieval core_list");
    handle = resident_handle(id, plan_);
    device(handle != nullptr, "cannot open retrieval device");
    rt = bmrt_create(handle);
    device(rt != nullptr, "cannot create retrieval runtime");
    bmrt_set_flags(rt, BM_RUNTIME_SHARE_MEM);
    device(bmrt_load_bmodel(rt, path), "cannot load rerank model");
    require(plan_.inspect(rt), "inconsistent retrieval core count");
    for (int b : {1, 4, 8}) {
      for (int n = 128; n <= (b == 1 ? 4096 : 512); n *= 2) {
        Tensor x{BM_BFLOAT16, {b, n, 1024}}, rope{BM_BFLOAT16, {1, b*n, 1, 128}};
        std::vector<Tensor> in{x, rope, rope, {BM_BFLOAT16, {b, 1, n, n}}};
        for (int i = 0; i < 4; ++i) {
          const std::string name = "rerank_b"+std::to_string(b)+"_"+std::to_string(i);
          if (i == 3) in.push_back({BM_INT32, {b}});
          stages[{b,n}].push_back(resolve(rt, name, in, i == 3 ? Tensor{BM_BFLOAT16, {1,b,2}} : x));
        }
      }
    }
    io = std::make_unique<Inputs>(handle, path, 151669, 1024, 4096, 128, 1e6);
    last_rows = std::make_unique<Buffer>();
    last_rows->allocate(handle, 8*sizeof(int32_t));
  }

  void score(const int32_t* const* rows, const int* lengths, int count, float* out) {
    std::lock_guard<std::mutex> lock(mutex);
    device(!fault, "reranker faulted, reload required");
    require(rows && out, "null rerank argument");
    auto batches = plan_padded(lengths, count);
    for (int i = 0; i < count; ++i) {
      require(rows[i], "null document row");
      for (int j = 0; j < lengths[i]; ++j)
        require(rows[i][j] >= 0 && rows[i][j] < io->table.vocab, "invalid rerank token");
    }
    const int32_t pad_tok = 0;
    for (const auto& batch : batches) {
      const int cap = batch.capacity, valid = static_cast<int>(batch.rows.size()), n = batch.length;
      std::vector<uint16_t> x(cap*n*1024);
      for (int j = 0; j < valid; ++j) {
        int idx = batch.rows[j];
        io->table.lookup(rows[idx], lengths[idx], n, x.data()+j*n*1024);
      }
      for (int j = valid; j < cap; ++j) {
        io->table.lookup(&pad_tok, 1, n, x.data()+j*n*1024);
      }
      io->prepare(cap, n);
      io->hidden[0].put(x);
      last_rows->put(batch.last(lengths));
      const auto& group = stages.at({cap, n});
      for (int i = 0; i < 3; ++i)
        group[i].run(plan_, handle, rt, {io->hidden[i%2].mem, io->cosine.mem, io->sine.mem, io->mask.mem},
                     io->hidden[1-i%2].mem);
      group[3].run(plan_, handle, rt, {io->hidden[1].mem, io->cosine.mem, io->sine.mem, io->mask.mem,
                                last_rows->mem}, io->hidden[0].mem);
      uint16_t logits[16];
      device(bm_memcpy_d2s_partial(handle, logits, io->hidden[0].mem, cap*4) == BM_SUCCESS,
             "rerank readback failed");
      for (int j = 0; j < valid; ++j) out[batch.rows[j]] = margin(logits[j*2], logits[j*2+1]);
    }
  }
};

void report(const char** err, const char* message) noexcept {
  static thread_local char detail[512];
  std::snprintf(detail, sizeof(detail), "%s", message);
  if (err) *err = detail;
}
}  // namespace

extern "C" void* cv_rr3_open_with_cores(const char* path, int id, const char** err,
                                        const int* ids, int count, int declared) {
  try {
    auto session = std::make_unique<RankSession>();
    session->load(path, id, {ids, count, declared});
    return session.release();
  } catch (const std::exception& e) { report(err, e.what()); }
    catch (...) { report(err, "rerank load failed"); }
  return nullptr;
}

extern "C" void* cv_rr3_open(const char* path, int id, const char** err) {
  return cv_rr3_open_with_cores(path, id, err, nullptr, 0, 0);
}

extern "C" void cv_rr3_close(void* h) { delete static_cast<RankSession*>(h); }

extern "C" int cv_rr3_fault(void* h) { return !h || static_cast<RankSession*>(h)->fault; }

extern "C" int cv_rr3_batch(void* h, const int32_t* const* tokens, const int* sizes,
                            int count, float* scores, const char** err) {
  auto* session = static_cast<RankSession*>(h);
  try {
    require(session, "null rerank session");
    session->score(tokens, sizes, count, scores);
    return 0;
  } catch (const std::invalid_argument& e) { report(err, e.what()); }
    catch (const std::exception& e) {
      if (session) session->fault = true;
      report(err, e.what());
    } catch (...) {
      if (session) session->fault = true;
      report(err, "rerank forward failed");
    }
  return -1;
}
}  // namespace cv84x6::retrieval
