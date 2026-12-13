#pragma once
// Native 4-core static fused MiniCPM-V-4.7-35B-A3B engine C ABI.
// Zero torch/transformers dependency; supports 128K single-burst shifted Decode,
// zero-copy 4-core static Prefill (GDN + Causal FA + 18-IO 4x MoE), static
// multi-bucket 16x/4x ViT, multi-slot concurrent ION sessions, and Host-RAM
// prefix-cache snapshots.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

void* cv_mc47_open(const char* bmodel_path, int dev_id, int eos_id, int capacity);
void cv_mc47_close(void* handle);
bool cv_mc47_supports_batch(void* handle);
bool cv_mc47_step_batch(void* handle, const int32_t* ids, const int32_t* tokens, int n, int32_t* next);
int cv_mc47_net_count(void* handle);
const char* cv_mc47_net_name(void* handle, int index);
int cv_mc47_vit_max_patches(void* handle);

bool cv_mc47_reset(void* handle);
int cv_mc47_length(void* handle);
int cv_mc47_max_pos(void* handle);

// Run static multi-bucket 4-core ViT on one image slice.
// `mode`: 16 for 16x (window_index required), 4 for 4x (window_index ignored/NULL).
// `valid_patches`: actual patch count (divisible by 16 for 16x, 4 for 4x).
// `pixels_f32`: [3, 14, valid_patches * 14] row-major float32 normalized pixels.
// `pos_ids`: [valid_patches] int32.
// `reorder_index`: [valid_patches / 4] for 16x, or [valid_patches] for 4x.
// `window_index`: [valid_patches] for 16x, NULL for 4x.
// `out_embeds_f32`: [(valid_patches / mode) * 2048] float32.
bool cv_mc47_vit_forward(
    void* handle, int mode, int valid_patches,
    const float* pixels_f32, const int32_t* pos_ids,
    const int32_t* reorder_index, const int32_t* window_index,
    float* out_embeds_f32);

// Append `count` tokens to the active session slot (batched Prefill or Decode).
// `pos3_opt`: optional [3 * count] int32 array in [3, count] row-major order
//             (t[0..count), h[0..count), w[0..count)). When NULL, uses 1D
//             sequential positions starting from `max_pos + 1`.
// `img_row_idx_opt`: optional [count] int32 array; -1 for text token, >= 0 row
//                    index into `image_embeds_f32`.
// `image_embeds_f32`: [num_image_rows * 2048] float32 vision embeddings, or NULL.
// `out_next_token`: receives greedy argmax next token ID (optional).
// `out_logits_opt`: optional [248144] float32 full logits (NULL uses TPU ArgMax).
bool cv_mc47_append(
    void* handle, const int32_t* token_ids, int count,
    const int32_t* pos3_opt,
    const int32_t* img_row_idx_opt,
    const float* image_embeds_f32, int num_image_rows,
    int* out_next_token, float* out_logits_opt);

// Host-RAM prefix-cache snapshot / restore.
size_t cv_mc47_snapshot_size(void* handle);
bool cv_mc47_snapshot_save(void* handle, uint8_t* dst, size_t max_bytes, size_t* out_bytes);
bool cv_mc47_snapshot_restore(void* handle, const uint8_t* src, size_t bytes);

// Multi-slot zero-copy ION sessions (concurrent requests with zero crosstalk).
int cv_mc47_session_create(void* handle);
bool cv_mc47_session_destroy(void* handle, int slot_id);
bool cv_mc47_session_select(void* handle, int slot_id);
size_t cv_mc47_session_state_bytes(void* handle);
size_t cv_mc47_kv_bytes_per_token(void* handle);
size_t cv_mc47_linear_state_bytes(void* handle);

#ifdef __cplusplus
}
#endif
