#pragma once

#include "bmruntime_interface.h"
#include <cstdint>
#include <memory>
#include <vector>

namespace cv84x6 { class LaunchPlan; }
namespace cv84x6::aux {

struct Batch {
  int length;
  std::vector<int> indices;
};

std::vector<Batch> plan_batches(const std::vector<int>& lengths);
std::vector<uint16_t> pad_visibility(const uint8_t* visible, int n, int bucket);
int rope_axis(int bin);

// Device buffers are owned by this runner. The caller retains its BMRT context.
class FusedEmbed {
 public:
  FusedEmbed(bm_handle_t handle, void* bmrt);
  FusedEmbed(bm_handle_t handle, void* bmrt, const LaunchPlan& plan);
  ~FusedEmbed();
  void forward(const int32_t* const* tokens, const int* lengths,
               int count, int dimensions, float* output);
 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace cv84x6::aux
