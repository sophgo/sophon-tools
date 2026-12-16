// WeMM Omni's stateless text/image pipeline. The caller owns BMRT and
// serializes all calls, including the transition to a faulted handle.
#pragma once

#include "rerank_engine_io.h"
#include "vl_embed_engine.h"
#include <chrono>

namespace cv84x6::retrieval {

struct Omni {
  static constexpr int limit = 2048;
  static constexpr int max_patches = 2304;
  LaunchPlan plan_;
  bm_handle_t handle;
  void* rt;
  Inputs io;
  Buffer conv, rec, tri, lower, blocks, eye;
  Buffer pixels, rotation, indices, weights, padding;
  std::map<int, std::vector<Graph>> groups;
  std::map<int, Graph> vision;

  Omni(const LaunchPlan& plan, bm_handle_t h, void* runtime, const std::string& path, int width, bm_data_type_t type)
      : plan_(plan), handle(h), rt(runtime), io(h, path, 248078, width, limit, 64, 1e7, type) {
    bm_data_type_t mask_dt = BM_FLOAT32;
    const auto* g0 = bmrt_get_network_info(rt, "omni_group_0");
    if (g0 && g0->input_num == 10 && g0->input_dtypes[7] == type)
      mask_dt = type;
    for (int n = 64; n <= limit; n *= 2) {
      Tensor x{type, {1, n, width}}, rope{type, {1, n, 1, 64}};
      std::vector<Tensor> in{x, {type, {1, 4, 6144}}, {type, {1, 16, 128, 128}},
                             rope, rope, {type, {1, 1, n, n}}, {type, {32, 32}},
                             {mask_dt, {1, 1, 32, 32}}, {type, {4, 1, 32, 32}},
                             {mask_dt, {1, 1, 32, 32}}};
      for (int i = 0; i < 6; ++i)
        groups[n].push_back(resolve(rt, "omni_group_" + std::to_string(i), in, x));
    }
    for (int n : {256, 512, 1024, 1536, max_patches}) {
      vision.emplace(n, resolve(rt, "vit", {{BM_FLOAT32, {n, 1536}}, {BM_INT32, {n, 2}},
                                            {BM_INT32, {n, 4}}, {BM_FLOAT32, {n, 4, 1}},
                                            {BM_FLOAT32, {1, 1, n, n}}},
                                {type, {n/4, width}}));
    }
    // Every GDN receives the same immutable initial state. It is never
    // reused as output, so neither the previous request nor padding enters it.
    conv.init(h, std::vector<uint16_t>(4*6144));
    rec.init(h, std::vector<uint16_t>(16*128*128));
    std::vector<uint16_t> upper(1024), schur(4096);
    std::vector<float> low(1024), identity(1024);
    for (int r = 0; r < 32; ++r) {
      identity[r*32+r] = 1;
      for (int c = 0; c <= r; ++c) {
        low[r*32+c] = 1;
        upper[c*32+r] = encode16(1.f, type);
        for (int s = 0; s < 4; ++s)
          if (((r >> s) & 1) && (c >> s) == (r >> s)-1)
            schur[s*1024+r*32+c] = encode16(1.f, type);
      }
    }
    tri.init(h, upper);
    blocks.init(h, schur);
    if (mask_dt == type) {
      std::vector<uint16_t> low16(1024), id16(1024);
      for (int i = 0; i < 1024; ++i) {
        low16[i] = encode16(low[i], type);
        id16[i] = encode16(identity[i], type);
      }
      lower.init(h, low16);
      eye.init(h, id16);
    } else {
      lower.init(h, low);
      eye.init(h, identity);
    }
    pixels.allocate(h, max_patches*1536*4);
    rotation.allocate(h, max_patches*2*4);
    indices.allocate(h, max_patches*4*4);
    weights.allocate(h, max_patches*4*4);
    padding.allocate(h, max_patches*max_patches*4);
  }

  void image(const VisionInput& im, int offset) {
    const int count = im.patches();
    const auto it = vision.lower_bound(count);
    require(count > 0 && it != vision.end(), "invalid Omni grid");
    const int n = it->first;
    std::vector<int32_t> rot, idx;
    std::vector<float> w;
    vision_rot_pos(1, im.grid_h, im.grid_w, &rot);
    vision_pos_embed_interpolate(1, im.grid_h, im.grid_w, 48, &idx, &w);
    if (n == count) pixels.put(im.pixels);
    else {
      std::vector<float> data(n*1536);
      std::copy(im.pixels.begin(), im.pixels.end(), data.begin());
      pixels.put(data);
    }
    rot.resize(n*2);
    idx.resize(n*4);
    w.resize(n*4);
    rotation.put(rot);
    indices.put(idx);
    weights.put(w);
    std::vector<float> mask(n*n);
    for (int r = 0; r < n; ++r) std::fill(mask.begin()+r*n+count, mask.begin()+(r+1)*n, -10000.f);
    padding.put(mask);
    it->second.run(plan_, handle, rt, {pixels.mem, rotation.mem, indices.mem, weights.mem, padding.mem},
                   io.hidden[1].mem);
    const int stride = io.table.width*2;
    // This SDK submits a copy kernel asynchronously. Retire it before GDN.
    device(bm_memcpy_d2d_byte(handle, io.hidden[0].mem, offset*stride, io.hidden[1].mem,
                              0, count/4*stride) == BM_SUCCESS, "Omni vision copy failed");
    device(plan_.sync(handle) == BM_SUCCESS, "Omni vision copy sync failed");
  }

  void encode(const int32_t* ids, int n, const int32_t* pos, int rows,
              const VisionInput* im, int offset, std::vector<uint16_t>& pooled, VlEmbedTimings& times) {
    using Clock = std::chrono::steady_clock;
    auto before = Clock::now();
    auto mark = [&]() {
      auto now = Clock::now();
      double ms = std::chrono::duration<double, std::milli>(now-before).count();
      before = now;
      return ms;
    };
    require(ids[n-1] == 248077, "expected Omni pooling token");
    std::vector<uint16_t> x(rows*io.table.width);
    io.table.lookup(ids, n, rows, x.data());
    if (io.type == BM_FLOAT16) {
      // Convert only the gathered rows. The sidecar is bit-identical to
      // the checkpoint across all precision variants.
      for (int j = 0; j < n*io.table.width; ++j)
        x[j] = aux::float_to_fp16(aux::bf16_to_f32(x[j]));
    }
    io.hidden[0].put(x);
    times.embedding_ms = mark();
    if (im) {
      image(*im, offset);
      times.vision_ms = mark();
    }
    io.prepare(1, rows, pos);
    int src = 0;
    for (const auto& graph : groups.at(rows)) {
      graph.run(plan_, handle, rt, {io.hidden[src].mem, conv.mem, rec.mem, io.cosine.mem, io.sine.mem,
                             io.mask.mem, tri.mem, lower.mem, blocks.mem, eye.mem}, io.hidden[src^1].mem);
      src ^= 1;
    }
    auto last = bm_mem_from_device(bm_mem_get_device_addr(io.hidden[src].mem) +
                                   size_t(n-1)*io.table.width*2, pooled.size()*2);
    device(bm_memcpy_d2s(handle, pooled.data(), last) == BM_SUCCESS, "Omni pooling read failed");
    times.encoder_ms = mark();
  }
};

}  // namespace cv84x6::retrieval
