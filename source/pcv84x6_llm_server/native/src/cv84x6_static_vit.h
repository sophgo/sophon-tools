#pragma once
// Shared CV84X6 static multi-bucket 4-core BF16 Vision Tower helper for Qwen3.5/3.6/3.8 engines.
//
// Encapsulates:
//   1. Automatic detection of static multi-bucket 5-input `vit` (pixels, pos_ids, pos_idx,
//      pos_weight, attention_mask) vs legacy 4-input dynamic `vit` (automatic fallback).
//   2. Smallest-fit bucket selection (`N >= num_patches`, `num_patches % 4 == 0`).
//   3. NaN-safe host staging & zero-padding of `[num_patches, N)` for pixels/pos_ids/pos_idx/pos_weight
//      plus `[1, 1, 1, N]` attention_mask (`0.0` valid, `-10000.0` padded) in BF16 or F32.
//   4. Device tensor binding & valid merged-token output slicing (`[num_patches/4, hidden]`).
//
// Designed for direct reuse by:
//   - Stage 1: native/src/qwen36_moe_fast_engine.cpp (Qwen3.6 / Huihui-Qwen3.6)
//   - Stage 2: native/src/qwen38_fast_engine.cpp, native/src/qwen35_fast_engine.cpp

#include "bmlib_runtime.h"
#include "bmruntime_interface.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <utility>
#include <vector>

namespace cv84x6_vit {

constexpr float kStaticVitMaskPadVal = -10000.0f;

inline uint16_t f32_to_bf16_rne(float v) {
  uint32_t u = 0;
  std::memcpy(&u, &v, sizeof(u));
  if ((u & 0x7F800000u) == 0x7F800000u && (u & 0x007FFFFFu) != 0u) {
    return static_cast<uint16_t>((u >> 16) | 0x0040u);
  }
  const uint32_t lsb = (u >> 16) & 1u;
  u += 0x7FFFu + lsb;
  return static_cast<uint16_t>(u >> 16);
}

inline size_t vit_dtype_bytes(bm_data_type_t dt) {
  switch (dt) {
    case BM_BFLOAT16:
    case BM_FLOAT16:
    case BM_INT16:
    case BM_UINT16:
      return 2u;
    case BM_INT8:
    case BM_UINT8:
      return 1u;
    default:
      return 4u;
  }
}

struct StaticVitBucket {
  int patches = 0;
  int stage_idx = -1;
};

struct StaticVitSpec {
  bool is_static = false;
  int max_patches = 0;
  int patch_dim = 0;
  int out_hidden = 0;
  bm_data_type_t px_dtype = BM_FLOAT32;
  bm_data_type_t pw_dtype = BM_FLOAT32;
  bm_data_type_t mask_dtype = BM_FLOAT32;
  bm_data_type_t out_dtype = BM_BFLOAT16;
  std::vector<StaticVitBucket> buckets;  // sorted ascending by patches

  bool available() const { return max_patches > 0 && patch_dim > 0 && out_hidden > 0; }

  int select_stage(int num_patches, int* out_bucket_patches = nullptr) const {
    if (!is_static || num_patches <= 0 || num_patches > max_patches || (num_patches % 4) != 0) {
      return -1;
    }
    for (const auto& bk : buckets) {
      if (bk.patches >= num_patches) {
        if (out_bucket_patches) *out_bucket_patches = bk.patches;
        return bk.stage_idx;
      }
    }
    return -1;
  }
};

inline int64_t shape_num_elems(const bm_shape_t& sh) {
  if (sh.num_dims <= 0) return 0;
  int64_t n = 1;
  for (int i = 0; i < sh.num_dims; ++i) {
    if (sh.dims[i] <= 0) return 0;
    n *= static_cast<int64_t>(sh.dims[i]);
  }
  return n;
}

inline StaticVitSpec inspect_qwen35_vit(const bm_net_info_t* net) {
  StaticVitSpec spec{};
  if (!net || net->stage_num <= 0 || net->input_num < 4 || net->output_num < 1) {
    return spec;
  }

  // Static multi-bucket 5-input Qwen3.5/3.6/3.8 ViT:
  //   in0: [N, patch_dim], in1: [N, 2], in2: [N, 4], in3: [N, 4, 1], in4: [1, 1, 1, N]
  //   out0: [N/4, hidden_size]
  if (!net->is_dynamic && net->input_num == 5) {
    bool valid_static = true;
    int patch_dim = 0;
    int out_hidden = 0;
    std::vector<StaticVitBucket> bks;
    bks.reserve(static_cast<size_t>(net->stage_num));
    for (int st = 0; st < net->stage_num; ++st) {
      const auto& s = net->stages[st];
      const auto& sh0 = s.input_shapes[0];
      const auto& sh1 = s.input_shapes[1];
      const auto& sh2 = s.input_shapes[2];
      const auto& sh3 = s.input_shapes[3];
      const auto& sh4 = s.input_shapes[4];
      const auto& sho = s.output_shapes[0];
      if (sh0.num_dims != 2 || sh1.num_dims != 2 || sh2.num_dims != 2 || sh3.num_dims != 3 ||
          sho.num_dims != 2) {
        valid_static = false;
        break;
      }
      const int n = sh0.dims[0];
      const int pd = sh0.dims[1];
      const int oh = sho.dims[1];
      if (n <= 0 || (n % 4) != 0 || pd <= 0 || oh <= 0) {
        valid_static = false;
        break;
      }
      if (sh1.dims[0] != n || sh1.dims[1] != 2 ||
          sh2.dims[0] != n || sh2.dims[1] != 4 ||
          sh3.dims[0] != n || sh3.dims[1] != 4 || sh3.dims[2] != 1 ||
          shape_num_elems(sh4) != static_cast<int64_t>(n) ||
          sho.dims[0] != (n / 4)) {
        valid_static = false;
        break;
      }
      if (patch_dim == 0) {
        patch_dim = pd;
        out_hidden = oh;
      } else if (patch_dim != pd || out_hidden != oh) {
        valid_static = false;
        break;
      }
      bks.push_back(StaticVitBucket{n, st});
    }
    if (valid_static && !bks.empty()) {
      std::sort(bks.begin(), bks.end(),
                [](const StaticVitBucket& a, const StaticVitBucket& b) {
                  return a.patches < b.patches;
                });
      spec.is_static = true;
      spec.buckets = std::move(bks);
      spec.max_patches = spec.buckets.back().patches;
      spec.patch_dim = patch_dim;
      spec.out_hidden = out_hidden;
      spec.px_dtype = net->input_dtypes[0];
      spec.pw_dtype = net->input_dtypes[3];
      spec.mask_dtype = net->input_dtypes[4];
      spec.out_dtype = net->output_dtypes[0];
      return spec;
    }
  }

  // Legacy 4-input dynamic ViT fallback.
  const auto& vst = net->stages[0];
  if (vst.input_shapes[0].num_dims == 2 && vst.output_shapes[0].num_dims == 2) {
    spec.is_static = false;
    spec.max_patches = vst.input_shapes[0].dims[0];
    spec.patch_dim = vst.input_shapes[0].dims[1];
    spec.out_hidden = vst.output_shapes[0].dims[1];
    spec.px_dtype = net->input_dtypes[0];
    spec.pw_dtype = net->input_dtypes[3];
    spec.mask_dtype = BM_FLOAT32;
    spec.out_dtype = net->output_dtypes[0];
  }
  return spec;
}

struct StaticVitPackedHost {
  std::vector<uint8_t> px_bytes;
  std::vector<int32_t> pid;
  std::vector<int32_t> pidx;
  std::vector<uint8_t> pw_bytes;
  std::vector<uint8_t> mask_bytes;
};

// Pack and zero-pad caller F32/I32 inputs to `bucket_patches`, building `[1, 1, 1, bucket_patches]`
// attention_mask (`0.0` valid, `-10000.0` padded) in the network's native dtype (BF16 or F32).
inline bool pack_static_vit_inputs(const StaticVitSpec& spec,
                                   int bucket_patches,
                                   int num_patches,
                                   const float* pixels,
                                   const int32_t* pos_ids,
                                   const int32_t* pos_idx,
                                   const float* pos_weight,
                                   StaticVitPackedHost* out) {
  if (!spec.is_static || !out || !pixels || !pos_ids || !pos_idx || !pos_weight) return false;
  if (num_patches <= 0 || num_patches > bucket_patches || (num_patches % 4) != 0) return false;
  if ((bucket_patches % 4) != 0 || spec.patch_dim <= 0) return false;

  const size_t n_valid = static_cast<size_t>(num_patches);
  const size_t n_bucket = static_cast<size_t>(bucket_patches);
  const size_t pdim = static_cast<size_t>(spec.patch_dim);

  // 1) input_states [N, patch_dim] — valid rows converted/copied, padded rows strictly zeroed.
  const size_t px_elem_b = vit_dtype_bytes(spec.px_dtype);
  out->px_bytes.assign(n_bucket * pdim * px_elem_b, 0u);
  if (spec.px_dtype == BM_BFLOAT16) {
    auto* dst = reinterpret_cast<uint16_t*>(out->px_bytes.data());
    const size_t valid_elems = n_valid * pdim;
    for (size_t i = 0; i < valid_elems; ++i) dst[i] = f32_to_bf16_rne(pixels[i]);
  } else if (spec.px_dtype == BM_FLOAT32) {
    std::memcpy(out->px_bytes.data(), pixels, n_valid * pdim * sizeof(float));
  } else {
    return false;
  }

  // 2) position_ids [N, 2] — padded rows set to 0 (safe in-bounds rotary gather).
  out->pid.assign(n_bucket * 2u, 0);
  std::memcpy(out->pid.data(), pos_ids, n_valid * 2u * sizeof(int32_t));

  // 3) pos_idx [N, 4] — padded rows set to 0 (safe in-bounds pos_embed gather).
  out->pidx.assign(n_bucket * 4u, 0);
  std::memcpy(out->pidx.data(), pos_idx, n_valid * 4u * sizeof(int32_t));

  // 4) pos_weight [N, 4, 1] — padded rows strictly zeroed.
  const size_t pw_elem_b = vit_dtype_bytes(spec.pw_dtype);
  out->pw_bytes.assign(n_bucket * 4u * pw_elem_b, 0u);
  if (spec.pw_dtype == BM_BFLOAT16) {
    auto* dst = reinterpret_cast<uint16_t*>(out->pw_bytes.data());
    const size_t valid_elems = n_valid * 4u;
    for (size_t i = 0; i < valid_elems; ++i) dst[i] = f32_to_bf16_rne(pos_weight[i]);
  } else if (spec.pw_dtype == BM_FLOAT32) {
    std::memcpy(out->pw_bytes.data(), pos_weight, n_valid * 4u * sizeof(float));
  } else {
    return false;
  }

  // 5) attention_mask [1, 1, 1, N] — 0.0 for [0, num_patches), -10000.0 for [num_patches, N).
  const size_t mask_elem_b = vit_dtype_bytes(spec.mask_dtype);
  out->mask_bytes.assign(n_bucket * mask_elem_b, 0u);
  if (spec.mask_dtype == BM_BFLOAT16) {
    auto* dst = reinterpret_cast<uint16_t*>(out->mask_bytes.data());
    const uint16_t pad_bf16 = f32_to_bf16_rne(kStaticVitMaskPadVal);
    for (size_t i = n_valid; i < n_bucket; ++i) dst[i] = pad_bf16;
  } else if (spec.mask_dtype == BM_FLOAT32) {
    auto* dst = reinterpret_cast<float*>(out->mask_bytes.data());
    for (size_t i = n_valid; i < n_bucket; ++i) dst[i] = kStaticVitMaskPadVal;
  } else {
    return false;
  }

  return true;
}

inline bm_device_mem_t vit_mem_slice(const bm_device_mem_t& base, size_t bytes) {
  return bm_mem_from_device(base.u.device.device_addr, static_cast<unsigned int>(bytes));
}

inline void bind_static_vit_tensors(const bm_net_info_t* net,
                                    int stage_idx,
                                    const bm_device_mem_t& in_px,
                                    size_t px_bytes,
                                    const bm_device_mem_t& in_pid,
                                    size_t pid_bytes,
                                    const bm_device_mem_t& in_pidx,
                                    size_t pidx_bytes,
                                    const bm_device_mem_t& in_pw,
                                    size_t pw_bytes,
                                    const bm_device_mem_t& in_mask,
                                    size_t mask_bytes,
                                    const bm_device_mem_t& out_mem,
                                    size_t out_bytes,
                                    bm_tensor_t ins[5],
                                    bm_tensor_t* out0) {
  const auto& st = net->stages[stage_idx];
  auto set_t = [](bm_tensor_t& t, bm_device_mem_t m, bm_data_type_t dt, const bm_shape_t& sh) {
    t = {};
    bmrt_tensor_with_device(&t, m, dt, sh);
    t.st_mode = BM_STORE_1N;
  };
  set_t(ins[0], vit_mem_slice(in_px, px_bytes), net->input_dtypes[0], st.input_shapes[0]);
  set_t(ins[1], vit_mem_slice(in_pid, pid_bytes), net->input_dtypes[1], st.input_shapes[1]);
  set_t(ins[2], vit_mem_slice(in_pidx, pidx_bytes), net->input_dtypes[2], st.input_shapes[2]);
  set_t(ins[3], vit_mem_slice(in_pw, pw_bytes), net->input_dtypes[3], st.input_shapes[3]);
  set_t(ins[4], vit_mem_slice(in_mask, mask_bytes), net->input_dtypes[4], st.input_shapes[4]);
  set_t(*out0, vit_mem_slice(out_mem, out_bytes), net->output_dtypes[0], st.output_shapes[0]);
}

// Crop valid `[0, num_patches/4)` merged output rows into caller BF16 buffer.
inline bool crop_static_vit_output(const StaticVitSpec& spec,
                                   int num_patches,
                                   const void* raw_out,
                                   uint16_t* out_bf16) {
  if (!raw_out || !out_bf16 || num_patches <= 0 || (num_patches % 4) != 0 || spec.out_hidden <= 0) {
    return false;
  }
  const size_t valid_elems = static_cast<size_t>(num_patches / 4) * static_cast<size_t>(spec.out_hidden);
  if (spec.out_dtype == BM_BFLOAT16) {
    std::memcpy(out_bf16, raw_out, valid_elems * sizeof(uint16_t));
    return true;
  }
  if (spec.out_dtype == BM_FLOAT32) {
    const auto* src = static_cast<const float*>(raw_out);
    for (size_t i = 0; i < valid_elems; ++i) out_bf16[i] = f32_to_bf16_rne(src[i]);
    return true;
  }
  return false;
}

}  // namespace cv84x6_vit
