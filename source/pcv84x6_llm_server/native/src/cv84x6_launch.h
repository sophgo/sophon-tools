#pragma once

#include "cv84x6_cores.h"
#include <bmlib_runtime.h>
#include <bmruntime_interface.h>

#include <array>
#include <cstdlib>
#include <memory>
#include <string_view>

// Older libsophon builds lack affinity. Keep the unbound ABI usable there,
// but never pretend to have pinned a model on such a runtime.
extern "C" bm_status_t bm_set_core_affinity(bm_handle_t, int, int) __attribute__((weak));

namespace cv84x6 {

constexpr int kMaxCores = 4;

constexpr bool supported_cores(int n) { return n == 1 || n == 2 || n == 4; }

// One plan per engine, populated only during load. The driver stores affinity
// on a device handle, so it must never be rebound under a different engine.
class LaunchPlan {
 public:
  bool configure(CoreOptions options) {
    return configure(options.ids, options.count, options.declared);
  }

  bool configure(const int* ids, int size, int declared = 0) {
    if ((ids == nullptr) != (size == 0) || (size && !supported_cores(size)) ||
        (declared && (!supported_cores(declared) || (size && size != declared))))
      return false;
    for (int i = 0; i < size; ++i) {
      if (ids[i] < 0 || ids[i] >= kMaxCores || (i && ids[i] != ids[i - 1] + 1))
        return false;
    }
    for (int i = 0; i < size; ++i) ids_[i] = ids[i];
    size_ = size;
    expected_ = declared ? declared : size;
    direct_ = size == 0;
    unbound_fence_ = nullptr;
    return true;
  }

  // Launcher_CV84X6::static_subnet only passes the block count to the
  // mailbox. bmdev_mbox_submit also needs the exact contiguous handle range.
  bool bind(bm_handle_t handle) const {
    return !size_ || (bm_set_core_affinity &&
                      bm_set_core_affinity(handle, ids_[0], size_) == BM_SUCCESS);
  }

  // For process-lifetime device handles. Zero denotes
  // an unbound handle, including when the manifest declares a logical width.
  int mask() const { return ((1 << size_) - 1) << ids_[0]; }
  int cores() const { return cores_; }

  enum class Legacy { None, Vision, OcrLookup };

  template <class Visit>
  bool inspect(void* runtime, Visit visit, Legacy legacy = Legacy::None) {
    const auto count = bmrt_get_network_number(runtime);
    if (count <= 0) return false;
    const char** names = nullptr;
    bmrt_get_network_names(runtime, &names);
    std::unique_ptr<const char*, decltype(&std::free)> guard(names, &std::free);
    if (!names) return false;

    int width = 0;
    bool scalar = false;
    for (int i = 0; i < count; ++i) {
      if (!names[i]) return false;
      const auto* net = bmrt_get_network_info(runtime, names[i]);
      if (!net || !supported_cores(net->core_num)) return false;
      if (net->core_num == 1 &&
          ((legacy == Legacy::Vision && is_vision(names[i])) ||
           (legacy == Legacy::OcrLookup && is_ocr_lookup(names[i], *net)))) {
        scalar = true;
      } else {
        if (width && width != net->core_num) return false;
        width = net->core_num;
      }
      visit(names[i], net);
    }
    cores_ = width ? width : 1;
    mixed_ = scalar && cores_ > 1 ? legacy : Legacy::None;
    // The only shipped mixed-width OCR embedding has stages [1, 4].
    if (mixed_ == Legacy::OcrLookup && cores_ != 4) return false;
    if (expected_ && cores_ != expected_) return false;
    // mbox_claim may move consecutive unbound launches onto disjoint
    // hardware queues. A dependent graph can then read unfinished output.
    // Full-width and explicitly bound bursts keep their original ordering.
    direct_ = !size_ && cores_ == kMaxCores;
    unbound_fence_ = nullptr;
    if (!size_ && !direct_) {
      unbound_fence_ = static_cast<bm_handle_t>(bmrt_get_bm_handle(runtime));
      if (!unbound_fence_) return false;
    }
    return true;
  }

  bool inspect(void* runtime, Legacy legacy = Legacy::None) {
    return inspect(runtime, [](const char*, const bm_net_info_t*) {}, legacy);
  }

  bool launch(void* runtime, const char* name, const bm_tensor_t* in, int ni, bm_tensor_t* out,
              int no, bool user_mem, bool user_stmode) const {
    auto submit = [&] {
      return bmrt_launch_tensor_ex(runtime, name, in, ni, out, no, user_mem, user_stmode);
    };
    if (direct_) return submit();
    if (unbound_fence_) return submit() && bm_thread_sync(unbound_fence_) == BM_SUCCESS;
    // Legacy ViT submits one block within the bound range. Never let BMRT
    // silently extend a short list to cover a wider text graph.
    int width = size_;
    if (mixed_ == Legacy::Vision && is_vision(name)) {
      // Some legacy volumes have both scalar and wide vision stages.
      const auto* net = bmrt_get_network_info(runtime, name);
      if (!net) return false;
      width = net->core_num;
    } else if (mixed_ == Legacy::OcrLookup && std::string_view(name) == "embedding") {
      // BMRT net_info exposes only stage 0. The long stage still needs all
      // four physical IDs. A short list would be silently extended by BMRT.
      if (ni != 1 || !in || in->shape.num_dims != 2 || in->shape.dims[0] != 1) return false;
      if (in->shape.dims[1] == 1) width = 1;
      else if (in->shape.dims[1] != 2048) return false;
    }
    return bmrt_launch_tensor_multi_cores(runtime, name, in, ni, out, no, user_mem,
                                          user_stmode, ids_.data(), width);
  }

  // BMRT's host data path stages the tensors and waits internally.
  bool launch_host(void* runtime, const bm_net_info_t* net, void** inputs,
                   void** outputs, bm_shape_t* shapes) const {
    const auto* in_shapes = net->stages[0].input_shapes;
    if (!size_)
      return bmrt_launch_data(runtime, net->name, inputs, in_shapes, net->input_num,
                              outputs, shapes, net->output_num, true);
    if (net->core_num < 1 || net->core_num > size_) return false;
    return bmrt_launch_data_multi_cores(runtime, net->name, inputs, in_shapes, net->input_num,
                                       outputs, shapes, net->output_num, true,
                                       ids_.data(), net->core_num);
  }

  bm_status_t sync(bm_handle_t handle) const {
    if (!size_) return bm_thread_sync(handle);
    // CV84X6's BMDEV_THREAD_SYNC_API folds all physical ids onto a single
    // completion sequence per submitting thread. One wait covers the group.
    return bm_thread_sync_from_core(handle, ids_[0]);
  }

 private:
  static bool is_vision(std::string_view name) {
    return name == "vit" || name == "minicpmv47_vit_16x" || name == "minicpmv47_vit_4x" ||
           name.find("qwen4_vision_") == 0;
  }

  static bool is_ocr_lookup(std::string_view name, const bm_net_info_t& net) {
    if (name != "embedding" || net.input_num != 1 || net.stage_num != 2 || !net.stages)
      return false;
    const auto* first = net.stages[0].input_shapes;
    const auto* last = net.stages[1].input_shapes;
    return first && last && first->num_dims == 2 && last->num_dims == 2 &&
           first->dims[0] == 1 && first->dims[1] == 1 &&
           last->dims[0] == 1 && last->dims[1] == 2048;
  }

  std::array<int, kMaxCores> ids_{};
  int size_ = 0;
  int expected_ = 0;
  int cores_ = 0;
  Legacy mixed_ = Legacy::None;
  bool direct_ = true;  // Preserve the default four-core fast path.
  bm_handle_t unbound_fence_ = nullptr;
};

}  // namespace cv84x6
