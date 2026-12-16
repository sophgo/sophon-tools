// Device buffers for serialized Qwen4 decode. Live GDN state is per layer.
// K/V staging is shared across layers and has no session ownership.
#pragma once
#include "cv84x6_launch.h"
#include <bmruntime_interface.h>
#include <algorithm>
#include <array>
#include <limits>
#include <cstring>

class Qwen4DecodeIO {
 public:
  explicit Qwen4DecodeIO(const cv84x6::LaunchPlan& plan) : plan_(plan) {}

 private:
  const cv84x6::LaunchPlan& plan_;

  struct Buffer {
    bm_device_mem_t mem{};
    unsigned capacity = 0;

    bool reserve(bm_handle_t device, unsigned size) {
      if (capacity >= size) return true;
      bm_device_mem_t replacement{};
      if (bm_malloc_device_byte_heap_mask(device, &replacement, 3, size) != BM_SUCCESS)
        return false;
      release(device);
      mem = replacement;
      capacity = size;
      return true;
    }

    void release(bm_handle_t device) {
      if (capacity) bm_free_device(device, mem);
      capacity = 0;
    }
  };

  static constexpr unsigned state_bytes = 32 * 128 * 128 * sizeof(float);
  static constexpr int max_ports = 9;
  std::array<Buffer, 40> layers{};
  Buffer next;
  Buffer keys, values;
  int previous_rows = 0;
  bool kv_initialized = false;
  std::array<Buffer, max_ports> input_scratch{}, output_scratch{};

  static bool prepare(bm_handle_t device, Buffer& buffer, bm_tensor_t& tensor,
                      bm_data_type_t type, bm_shape_t shape, size_t max_bytes) {
    if (type != BM_FLOAT32 && type != BM_INT32) return false;
    const size_t bytes = bmrt_shape_count(&shape) * sizeof(float);
    if (bytes == 0 || max_bytes < bytes || max_bytes > std::numeric_limits<unsigned>::max())
      return false;
    if (!buffer.reserve(device, static_cast<unsigned>(max_bytes))) return false;
    bmrt_tensor_with_device(&tensor, buffer.mem, type, shape);
    return true;
  }

  struct Port {
    Buffer* storage = nullptr;
    size_t transfer = std::numeric_limits<size_t>::max();
  };
  using Ports = std::array<Port, max_ports>;

  static bool supported(const bm_net_info_t& net) {
    return !net.is_dynamic && net.stage_num == 1 && net.input_num > 0 &&
           net.input_num <= max_ports && net.output_num > 0 && net.output_num <= max_ports;
  }

  // No copies or launches have taken place when this returns zero.
  int dispatch(bm_handle_t device, void* runtime, const bm_net_info_t& net,
               void** inputs, void** outputs, const Ports& uploads, const Ports& downloads) {
    const auto& stage = net.stages[0];
    std::array<bm_tensor_t, max_ports> in{}, out{};
    for (int i = 0; i < net.input_num; ++i) {
      auto& storage = uploads[i].storage ? *uploads[i].storage : input_scratch[i];
      if (!prepare(device, storage, in[i], net.input_dtypes[i], stage.input_shapes[i],
                   net.max_input_bytes[i])) return 0;
    }
    for (int i = 0; i < net.output_num; ++i) {
      auto& storage = downloads[i].storage ? *downloads[i].storage : output_scratch[i];
      if (!prepare(device, storage, out[i], net.output_dtypes[i], stage.output_shapes[i],
                   net.max_output_bytes[i])) return 0;
    }
    for (int i = 0; i < net.input_num; ++i) {
      auto bytes = std::min(uploads[i].transfer, bmrt_tensor_bytesize(&in[i]));
      if (bytes && bm_memcpy_s2d_partial(device, in[i].device_mem, inputs[i], bytes) != BM_SUCCESS)
        return -1;
    }
    const bool launched = plan_.launch(runtime, net.name, in.data(), net.input_num,
                                                out.data(), net.output_num, true, false);
    const auto sync = plan_.sync(device);
    if (!launched || sync != BM_SUCCESS) return -1;
    for (int i = 0; i < net.output_num; ++i) {
      auto bytes = std::min(downloads[i].transfer, bmrt_tensor_bytesize(&out[i]));
      if (bytes && bm_memcpy_d2s_partial(device, outputs[i], out[i].device_mem, bytes) != BM_SUCCESS)
        return -1;
    }
    return 1;
  }

public:
  // 1: committed, 0: no launch or transfer (safe to use host path),
  // -1: device error (caller poisons the model until unload).
  int recurrent(bm_handle_t device, void* runtime, const bm_net_info_t& net,
                int layer, int in_state, int out_state, bool reuse,
                void** inputs, void** outputs) {
    if (!supported(net) || layer < 0 || layer >= static_cast<int>(layers.size()) ||
        in_state < 0 || in_state >= net.input_num || out_state < 0 || out_state >= net.output_num)
      return 0;
    const auto& stage = net.stages[0];
    const auto is_state = [](const bm_shape_t& s, bm_data_type_t t) {
      return t == BM_FLOAT32 && s.num_dims == 3 &&
             s.dims[0] == 32 && s.dims[1] == 128 && s.dims[2] == 128;
    };
    if (!is_state(stage.input_shapes[in_state], net.input_dtypes[in_state]) ||
        !is_state(stage.output_shapes[out_state], net.output_dtypes[out_state])) return 0;
    auto& previous = layers[layer];
    if (reuse && !previous.capacity) return -1;
    if (reuse && previous.capacity < net.max_input_bytes[in_state]) return 0;
    Ports uploads{}, downloads{};
    uploads[in_state] = {&previous, reuse ? 0u : state_bytes};
    downloads[out_state] = {&next, 0};
    int status = dispatch(device, runtime, net, inputs, outputs, uploads, downloads);
    // A single spare is safe across all layers only after the consuming
    // dispatch has retired. Live state never aliases an input or output.
    if (status == 1) std::swap(previous, next);
    return status;
  }

  int attention(bm_handle_t device, void* runtime, const bm_net_info_t& net, int rows,
                void** inputs, void** outputs) {
    if (!supported(net) || net.input_num != 5 || net.output_num != 1 ||
        std::strcmp(net.input_names[2], "keys") || std::strcmp(net.input_names[3], "values"))
      return 0;
    const auto& stage = net.stages[0];
    constexpr int capacity = 2304;
    constexpr size_t row_bytes = 2 * 256 * sizeof(float);
    if (rows <= 0 || rows > capacity) return 0;
    for (int i : {2, 3}) {
      const auto& s = stage.input_shapes[i];
      if (net.input_dtypes[i] != BM_FLOAT32 || s.num_dims != 3 ||
          s.dims[0] != capacity || s.dims[1] != 2 || s.dims[2] != 256) return 0;
    }
    // The host owns canonical, zero-padded K/V. Stage one complete pair on
    // first use. When switching to a shorter prefix, overwrite the previous
    // high water mark too, including its now-zero suffix.
    const bool initialized = kv_initialized && keys.capacity >= net.max_input_bytes[2] &&
                             values.capacity >= net.max_input_bytes[3];
    const size_t bytes = (initialized ? std::max(rows, previous_rows) : capacity) * row_bytes;
    Ports uploads{};
    uploads[2] = {&keys, bytes};
    uploads[3] = {&values, bytes};
    int status = dispatch(device, runtime, net, inputs, outputs, uploads, {});
    if (status == 1) {
      previous_rows = rows;
      kv_initialized = true;
    }
    return status;
  }

  bool read(bm_handle_t device, int layer, void* host, size_t bytes) const {
    return layer >= 0 && layer < static_cast<int>(layers.size()) && host &&
           bytes == state_bytes && layers[layer].capacity >= bytes &&
           bm_memcpy_d2s_partial(device, host, layers[layer].mem, bytes) == BM_SUCCESS;
  }

  void release_scratch(bm_handle_t device) {
    for (auto& b : input_scratch) b.release(device);
    for (auto& b : output_scratch) b.release(device);
  }

  void release_recurrent(bm_handle_t device) {
    for (auto& b : layers) b.release(device);
    next.release(device);
    release_scratch(device);
  }

  void release_kv(bm_handle_t device) {
    keys.release(device);
    values.release(device);
    previous_rows = 0;
    kv_initialized = false;
    release_scratch(device);
  }
};
