#pragma once

#include <bmlib_runtime.h>
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <memory>
#include <new>
#include <string>

namespace cv84x6::shifted {

inline bm_device_mem_t view_mem(const bm_device_mem_t& base, size_t offset, size_t size) {
  return bm_mem_from_device(base.u.device.device_addr + offset, static_cast<unsigned int>(size));
}

// Host snapshot ABI. Recurrent state is serialized layer by layer, regardless
// of whether the engine maps it by stage (MiniCPM) or by layer (Qwen3.6).
struct SnapshotHeader {
  uint32_t magic;
  uint32_t version;
  int32_t length;
  int32_t max_pos;
  int32_t conv_bank;
  int32_t num_linear;
  int32_t num_stages;
  int32_t reserved[9];
};
static_assert(sizeof(SnapshotHeader) == 64, "SnapshotHeader must be 64 bytes");

struct Geometry {
  uint32_t magic, version;
  int stages, linear_per_stage;
  size_t conv_bytes, rec_bytes, kv_row;

  constexpr int linear() const { return stages * linear_per_stage; }
  constexpr size_t bytes(int length) const {
    return sizeof(SnapshotHeader) + linear() * (conv_bytes + rec_bytes) +
           stages * 2u * size_t(length) * kv_row;
  }
};

// Shared lifecycle for shifted GDN/FA models. Each engine owns the slot
// buffers, the decode window policy, the packed-page format and its masks.
template <class Engine>
struct Sessions {
  bool zero_kv_range(bm_device_mem_t* hk, bm_device_mem_t* hv,
                     int row_start, int row_end) {
    auto& e = static_cast<Engine&>(*this);
    if (row_end <= row_start) return true;
    const size_t off_b = size_t(row_start) * Engine::geometry.kv_row;
    const size_t len_b = size_t(row_end - row_start) * Engine::geometry.kv_row;
    int z = 0;
    for (int s = 0; s < Engine::geometry.stages; ++s) {
      if (bm_memset_device_ext(e.dev, &z, 1, view_mem(hk[s], off_b, len_b)) != BM_SUCCESS ||
          bm_memset_device_ext(e.dev, &z, 1, view_mem(hv[s], off_b, len_b)) != BM_SUCCESS) {
        Engine::kv_error("zero_kv_range bm_memset_device_ext failed");
        e.hw_fault = true;
        e.failed = true;
        return false;
      }
      if (((s & 3) == 3) || (s + 1 == Engine::geometry.stages)) {
        if (!e.sync_dev()) return false;
      }
    }
    return true;
  }

  bool ensure_kv_capacity_and_zero(int need_rows) {
    auto& e = static_cast<Engine&>(*this);
    if (e.failed) return false;
    const int cap_max = std::max(64, std::max(e.capacity, e.max_stage_win));
    const int req = std::min(cap_max, std::max(need_rows, 64));
    if (e.kv_cap < req) {
      const int target = e.choose_kv_target(req, cap_max);
      const size_t alloc_b = (size_t(target) * Engine::geometry.kv_row + 4095u) & ~size_t(4095u);
      bm_device_mem_t new_hk[Engine::geometry.stages]{};
      bm_device_mem_t new_hv[Engine::geometry.stages]{};
      auto cleanup_new = [&]() {
        for (int s = 0; s < Engine::geometry.stages; ++s) {
          if (new_hv[s].size > 0) bm_free_device(e.dev, new_hv[s]);
          if (new_hk[s].size > 0) bm_free_device(e.dev, new_hk[s]);
        }
      };
      for (int s = 0; s < Engine::geometry.stages; ++s) {
        if (bm_malloc_device_byte(e.dev, &new_hk[s], static_cast<unsigned int>(alloc_b)) != BM_SUCCESS ||
            bm_malloc_device_byte(e.dev, &new_hv[s], static_cast<unsigned int>(alloc_b)) != BM_SUCCESS) {
          cleanup_new();
          Engine::kv_error("KV grow malloc failed (" + std::to_string(alloc_b) + " B/layer)");
          return false;
        }
      }
      if (e.length > 0 && e.kv_cap > 0) {
        const size_t copy_b = size_t(e.length) * Engine::geometry.kv_row;
        for (int s = 0; s < Engine::geometry.stages; ++s) {
          if (bm_memcpy_d2d_byte(e.dev, new_hk[s], 0, e.hk_buf[s], 0, copy_b) != BM_SUCCESS ||
              bm_memcpy_d2d_byte(e.dev, new_hv[s], 0, e.hv_buf[s], 0, copy_b) != BM_SUCCESS) {
            cleanup_new();
            Engine::kv_error("KV grow d2d copy failed");
            e.hw_fault = true;
            e.failed = true;
            return false;
          }
          if (((s & 3) == 3) || (s + 1 == Engine::geometry.stages)) {
            if (!e.sync_dev()) {
              cleanup_new();
              return false;
            }
          }
        }
      }
      for (int s = 0; s < Engine::geometry.stages; ++s) {
        if (e.hv_buf[s].size > 0) bm_free_device(e.dev, e.hv_buf[s]);
        if (e.hk_buf[s].size > 0) bm_free_device(e.dev, e.hk_buf[s]);
        e.hk_buf[s] = new_hk[s];
        e.hv_buf[s] = new_hv[s];
      }
      e.kv_cap = target;
      e.kv_zeroed_end = e.length;
    }
    if (e.kv_zeroed_end < req) {
      const int start = std::max(e.kv_zeroed_end, e.length);
      const int end = std::min(e.kv_cap, std::max(req, start + 256));
      if (end > start) {
        if (!zero_kv_range(e.hk_buf, e.hv_buf, start, end)) return false;
      }
      e.kv_zeroed_end = std::max(e.kv_zeroed_end, end);
    }
    return true;
  }

  int create_session() {
    auto& e = static_cast<Engine&>(*this);
    using SessionSlot = typename Engine::SessionSlot;
    if (e.failed) return -1;
    std::unique_ptr<SessionSlot> sl(new (std::nothrow) SessionSlot);
    if (!sl || !e.alloc_slot(*sl)) return -1;
    if (!e.zero_slot_state(*sl)) {
      e.free_slot(*sl);
      return -1;
    }
    const int sid = e.next_slot_id++;
    e.slots.emplace(sid, std::move(sl));
    return sid;
  }

  bool select_session(int slot_id) {
    auto& e = static_cast<Engine&>(*this);
    if (e.failed) return false;
    if (slot_id == e.active_slot_id) return true;
    auto it_dst = e.slots.find(slot_id);
    if (it_dst == e.slots.end()) return false;
    e.invalidate_masks();
    auto it_cur = e.slots.find(e.active_slot_id);
    if (it_cur != e.slots.end()) e.swap_slot_with_active(*it_cur->second);
    e.swap_slot_with_active(*it_dst->second);
    e.active_slot_id = slot_id;
    return true;
  }

  bool destroy_session(int slot_id) {
    auto& e = static_cast<Engine&>(*this);
    if (slot_id <= 0) return false;
    auto it = e.slots.find(slot_id);
    if (it == e.slots.end()) return false;
    if (slot_id == e.active_slot_id) {
      if (!select_session(0)) return false;
      it = e.slots.find(slot_id);
      if (it == e.slots.end()) return false;
    }
    e.free_slot(*it->second);
    e.slots.erase(it);
    return true;
  }

  size_t snapshot_bytes() const {
    return Engine::geometry.bytes(static_cast<const Engine&>(*this).length);
  }

  bool save_snapshot(uint8_t* dst, size_t max_bytes, size_t* out_bytes) {
    auto& e = static_cast<Engine&>(*this);
    constexpr auto g = Engine::geometry;
    if (e.failed || !dst || max_bytes < snapshot_bytes() || !e.unpack_snapshot()) return false;

    SnapshotHeader h{g.magic, g.version, e.length, e.max_pos, 0, g.linear(), g.stages, {}};
    std::memcpy(dst, &h, sizeof(h));
    size_t off = sizeof(h);
    auto copy = [&](bm_device_mem_t buffer, size_t bytes) {
      if (bm_memcpy_d2s_partial(e.dev, dst + off, buffer, static_cast<unsigned>(bytes)) != BM_SUCCESS)
        return false;
      off += bytes;
      return true;
    };
    for (const auto& mem : e.conv_stage_buf[e.conv_bank]) {
      if (!copy(mem, g.linear_per_stage * g.conv_bytes)) return false;
    }
    auto& rec = e.recurrent_memory();
    const size_t chunk = g.linear() * g.rec_bytes / std::size(rec);
    for (size_t i = 0; i < std::size(rec); ++i) {
      if (!e.read_cached(rec[i], e.recurrent_mapping()[i], dst + off, chunk)) return false;
      off += chunk;
    }
    if (e.length > 0) {
      const size_t bytes = size_t(e.length) * g.kv_row;
      for (int i = 0; i < g.stages; ++i) {
        if (!copy(view_mem(e.hk_buf[i], 0, bytes), bytes) ||
            !copy(view_mem(e.hv_buf[i], 0, bytes), bytes)) return false;
      }
    }
    if (out_bytes) *out_bytes = off;
    return true;
  }

  bool restore_snapshot(const uint8_t* src, size_t bytes) {
    auto& e = static_cast<Engine&>(*this);
    constexpr auto g = Engine::geometry;
    SnapshotHeader h{};
    if (e.failed || !src || bytes < sizeof(h)) return false;
    std::memcpy(&h, src, sizeof(h));
    if (h.magic != g.magic || h.version != g.version ||
        h.num_linear != g.linear() || h.num_stages != g.stages ||
        h.length < 0 || h.length > e.capacity || bytes != g.bytes(h.length)) return false;

    e.invalidate_masks();
    int need = std::max(h.length, e.initial_kv_cap());
    const int st = e.pick_decode_stage(0, h.length + 1);
    if (st >= 0) need = std::max(need, e.stage_wins[0][size_t(st)]);
    const int previous = e.length;
    e.length = 0;  // Reallocate without copying the superseded prefix.
    if (!ensure_kv_capacity_and_zero(need)) {
      e.length = previous;
      return false;
    }
    e.discard_packed_pages();
    // A shorter restore can reuse a larger allocation with stale, even NaN,
    // values. A masked read of those rows can still contaminate attention.
    const int stale_end = std::min(e.kv_cap, std::max(previous, need));
    if (stale_end > h.length) {
      if (!zero_kv_range(e.hk_buf, e.hv_buf, h.length, stale_end)) return false;
      e.kv_zeroed_end = std::max(e.kv_zeroed_end, stale_end);
    }

    size_t off = sizeof(h);
    auto copy = [&](bm_device_mem_t buffer, size_t size) {
      if (bm_memcpy_s2d_partial(e.dev, buffer, const_cast<uint8_t*>(src + off),
                                static_cast<unsigned>(size)) != BM_SUCCESS) return false;
      off += size;
      return true;
    };
    for (const auto& mem : e.conv_stage_buf[0]) {
      if (!copy(mem, g.linear_per_stage * g.conv_bytes)) return false;
    }
    auto& rec = e.recurrent_memory();
    const size_t chunk = g.linear() * g.rec_bytes / std::size(rec);
    for (size_t i = 0; i < std::size(rec); ++i) {
      std::memcpy(e.recurrent_mapping()[i], src + off, chunk);
      if (!e.flush_cached(rec[i], chunk)) return false;
      off += chunk;
    }
    if (h.length > 0) {
      const size_t rows = size_t(h.length) * g.kv_row;
      for (int i = 0; i < g.stages; ++i) {
        if (!copy(view_mem(e.hk_buf[i], 0, rows), rows) ||
            !copy(view_mem(e.hv_buf[i], 0, rows), rows)) return false;
      }
    }
    e.conv_bank = 0;
    e.length = h.length;
    e.max_pos = h.max_pos;
    return true;
  }
};

}  // namespace cv84x6::shifted
