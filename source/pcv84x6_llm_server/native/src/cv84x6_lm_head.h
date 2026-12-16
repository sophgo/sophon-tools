#pragma once

#include "cv84x6_launch.h"
#include <climits>
#include <cstdint>

namespace cv84x6 {

// Weight precision (native BF16, W8 or W4) is internal to the graph. Validate
// the public tensors before binding the vocabulary slabs and optional ArgMax pair.
inline bool valid_lm_head(const bm_net_info_t* net, int batch, int hidden, int chunk = 0,
                          bool allow_logits_only = false, bool fixed_argmax = false) {
  if (!net || !supported_cores(net->core_num) || batch <= 0 || net->stage_num < 1 || !net->stages || net->input_num != 1 ||
      !net->input_dtypes || !net->output_dtypes || net->input_dtypes[0] != BM_BFLOAT16 ||
      (net->output_num != net->core_num + 2 && !(allow_logits_only && net->output_num == net->core_num))) return false;
  const int n = net->core_num;
  const auto& st = net->stages[0];
  if (!st.input_shapes || !st.output_shapes || hidden <= 0) return false;
  auto fits = [](const bm_shape_t& shape, int64_t elements) {
    if (shape.num_dims <= 0 || size_t(shape.num_dims) > sizeof(shape.dims) / sizeof(shape.dims[0])) return false;
    for (int i = 0; i < shape.num_dims; ++i) {
      if (shape.dims[i] <= 0 || elements % shape.dims[i]) return false;
      elements /= shape.dims[i];
    }
    return elements == 1;
  };
  if (!fits(st.input_shapes[0], int64_t(batch) * hidden)) return false;
  if (!chunk) {
    if (st.output_shapes[0].num_dims != 2) return false;
    chunk = st.output_shapes[0].dims[1];
  }
  if (chunk <= 0 || chunk > INT_MAX / 8) return false;
  for (int c = 0; c < n; ++c) {
    if (net->output_dtypes[c] != BM_BFLOAT16 || !fits(st.output_shapes[c], int64_t(batch) * chunk)) return false;
  }
  if (net->output_num == net->core_num) return true;
  const auto val = net->output_dtypes[n], idx = net->output_dtypes[n + 1];
  return fits(st.output_shapes[n], int64_t(batch) * n) && fits(st.output_shapes[n + 1], int64_t(batch) * n) &&
         (val == BM_FLOAT32 || (!fixed_argmax && val == BM_BFLOAT16)) &&
         (idx == BM_INT32 || (!fixed_argmax && idx == BM_FLOAT32));
}

}  // namespace cv84x6
