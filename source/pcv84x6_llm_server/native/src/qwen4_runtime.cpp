// Typed, named BMRuntime dispatch for the static Qwen4 volume.
#include "cv84x6_device.h"
#include <bmruntime_interface.h>
#include <bmlib_runtime.h>
#include "qwen4_decode_io.h"
#include <algorithm>
#include <array>
#include <memory>
#include <new>
#include <vector>

namespace {
// The three graphs share caller-owned, non-aliasing buffers. BMRuntime's
// temporary/neuron areas may be reused by the next graph in this BModel.
enum Slot { Hidden, Skip, Injection, Shared, Logits, Ids, Weights, Experts, Updated, Slots };
constexpr std::array<unsigned, Slots> elements{2048, 8192, 4, 2048, 256, 8, 8, 8*2048, 8192};

struct Model {
  bm_handle_t device = nullptr;
  void* runtime = nullptr;
  std::array<bm_device_mem_t, Slots> scratch{};
  size_t allocated = 0;
  bool chain_failed = false;
  bool decode_failed = false;
  cv84x6::LaunchPlan plan;
  Qwen4DecodeIO decode{plan};
  ~Model() {
    while (allocated) bm_free_device(device, scratch[--allocated]);
    if (runtime) bmrt_destroy(runtime);
    decode.release_recurrent(device);
    decode.release_kv(device);
  }
};

template <size_t N>
bool bind_ports(const Model& m, const bm_net_info_t& net, bool output,
                const std::array<Slot,N>& slots, std::array<bm_tensor_t,N>& tensors) {
  const auto& stage = net.stages[0];
  for (size_t i = 0; i < N; ++i) {
    Slot slot = slots[i];
    auto dtype = (output ? net.output_dtypes : net.input_dtypes)[i];
    auto shape = (output ? stage.output_shapes : stage.input_shapes)[i];
    if (dtype != (slot == Ids ? BM_INT32 : BM_FLOAT32) ||
        bmrt_shape_count(&shape) != elements[slot] ||
        (output ? net.max_output_bytes : net.max_input_bytes)[i] > elements[slot] * 4) return false;
    bmrt_tensor_with_device(&tensors[i], m.scratch[slot], dtype, shape);
  }
  return true;
}

template <size_t I, size_t O>
bool submit(Model& m, const bm_net_info_t& net, const std::array<Slot,I>& in,
            const std::array<Slot,O>& out) {
  if (net.stage_num != 1 || net.is_dynamic || net.input_num != int(I) || net.output_num != int(O))
    return false;
  std::array<bm_tensor_t,I> inputs{};
  std::array<bm_tensor_t,O> outputs{};
  return bind_ports(m, net, false, in, inputs) && bind_ports(m, net, true, out, outputs) &&
         m.plan.launch(m.runtime, net.name, inputs.data(), I, outputs.data(), O,
                               true, false);
}
}

extern "C" {
void* cv_q4_open_with_cores(const char* path, int dev_id, const int* ids, int count, int declared) {
  std::unique_ptr<Model> m(new (std::nothrow) Model);
  if (!m) return nullptr;
  m->device = cv84x6::open_device(dev_id, m->plan, {ids, count, declared});
  if (!m->device) return nullptr;
  m->runtime = bmrt_create(m->device);
  if (!m->runtime || !bmrt_load_bmodel(m->runtime, path)) return nullptr;
  // Several old, untagged QSA volumes contain independently compiled graphs.
  // Preserve their original behaviour unless a width or placement is required.
  if ((count || declared) &&
      !m->plan.inspect(m->runtime, cv84x6::LaunchPlan::Legacy::Vision))
    return nullptr;
  return m.release();
}

void* cv_q4_open(const char* path, int dev_id) {
  return cv_q4_open_with_cores(path, dev_id, nullptr, 0, 0);
}

void cv_q4_close(Model* m) { delete m; }

int cv_q4_net_count(Model* m) { return bmrt_get_network_number(m->runtime); }

const char* cv_q4_net_name(Model* m, int index) {
  return bmrt_get_network_name(m->runtime, index);
}

const bm_net_info_t* cv_q4_net(Model* m, const char* name) {
  return bmrt_get_network_info(m->runtime, name);
}

int cv_q4_port_count(const bm_net_info_t* net, bool output) {
  if (!net || net->is_dynamic || net->stage_num != 1) return -1;
  return output ? net->output_num : net->input_num;
}

const char* cv_q4_port(const bm_net_info_t* net, bool output, int index,
                       int* dtype, int* rank, int* dims) {
  if (index < 0 || index >= cv_q4_port_count(net, output)) return nullptr;
  const auto& stage = net->stages[0];
  const auto& shape = (output ? stage.output_shapes : stage.input_shapes)[index];
  if (shape.num_dims < 1 || shape.num_dims > BM_MAX_DIMS_NUM) return nullptr;
  *dtype = (output ? net->output_dtypes : net->input_dtypes)[index];
  *rank = shape.num_dims;
  std::copy_n(shape.dims, shape.num_dims, dims);
  return (output ? net->output_names : net->input_names)[index];
}

// Called by the serialized Qwen4 backend. A failed launch/sync poisons this
// workspace until unload, including failures after a partially submitted chain.
bool cv_q4_experts(Model* m, const bm_net_info_t* route, const bm_net_info_t* bank,
                   const bm_net_info_t* merge, void** host, void* result) {
  if (!m || m->chain_failed || m->decode_failed || !route || !bank || !merge || !host || !result) return false;
  while (m->allocated < Slots) {
    const auto i = m->allocated;
    if (bm_malloc_device_byte_heap_mask(m->device, &m->scratch[i], 3, elements[i]*4) != BM_SUCCESS)
      return false;
    ++m->allocated;
  }
  for (size_t i = Hidden; i <= Logits; ++i) {
    if (!host[i] || bm_memcpy_s2d(m->device, m->scratch[i], host[i]) != BM_SUCCESS)
      return false;
  }
  bool ok = submit(*m, *route, std::array{Logits}, std::array{Ids, Weights}) &&
            submit(*m, *bank, std::array{Hidden, Ids}, std::array{Experts}) &&
            // The indexed MLP must retire before the merge reuses BMRuntime's
            // neuron workspace. Without this wait the first expert row drifts.
            m->plan.sync(m->device) == BM_SUCCESS &&
            submit(*m, *merge, std::array{Experts, Weights, Shared, Injection, Skip},
                   std::array{Updated});
  auto sync = m->plan.sync(m->device);
  m->chain_failed = !ok || sync != BM_SUCCESS;
  return !m->chain_failed && bm_memcpy_d2s(m->device, result, m->scratch[Updated]) == BM_SUCCESS;
}

int cv_q4_recurrent_forward(Model* m, const bm_net_info_t* net, int layer, int in_state,
                            int out_state, bool reuse, void** inputs, void** outputs) {
  if (!m || m->decode_failed || m->chain_failed || !net || !inputs || !outputs) return -1;
  int status = m->decode.recurrent(m->device, m->runtime, *net, layer, in_state,
                                    out_state, reuse, inputs, outputs);
  if (status < 0) m->decode_failed = true;
  return status;
}

bool cv_q4_recurrent_read(Model* m, int layer, void* host, size_t bytes) {
  if (!m || m->decode_failed) return false;
  if (m->decode.read(m->device, layer, host, bytes)) return true;
  m->decode_failed = true;
  return false;
}

void cv_q4_recurrent_release(Model* m) {
  // A failed submission may still own these buffers. Keep them until unload.
  if (m && !m->decode_failed) m->decode.release_recurrent(m->device);
}

int cv_q4_prefix_attention(Model* m, const bm_net_info_t* net, int rows,
                           void** inputs, void** outputs) {
  if (!m || m->decode_failed || m->chain_failed || !net || !inputs || !outputs) return -1;
  int status = m->decode.attention(m->device, m->runtime, *net, rows, inputs, outputs);
  if (status < 0) m->decode_failed = true;
  return status;
}

void cv_q4_prefix_release(Model* m) {
  if (m && !m->decode_failed) m->decode.release_kv(m->device);
}

bool cv_q4_forward(Model* m, const bm_net_info_t* net, void** inputs, void** outputs) {
  if (!m || m->decode_failed || cv_q4_port_count(net, false) < 1) return false;
  std::vector<bm_shape_t> shapes(net->output_num);
  return m->plan.launch_host(m->runtime, net, inputs, outputs, shapes.data());
}
}
