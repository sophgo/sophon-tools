// Qwen3-ASR static graphs from Qwen3AsrFused4Core.py. All IO_TAG addresses
// belong to this engine. In particular, BMRT stage input_mems are not buffers.
#include "cv84x6_device.h"
#include "asr_engine.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <initializer_list>
#include <mutex>
#include <vector>

#include "aux_common.h"
#include "bmlib_runtime.h"
#include "bmruntime_interface.h"

namespace cv84x6 {
namespace {
using Mem = bm_device_mem_t;
using Shape = std::initializer_list<int>;
using Net = const bm_net_info_t*;
constexpr int kLayers = 28;
constexpr int kGroups = (kLayers + 2) / 3;
constexpr int kVocab = 151936;
constexpr int kChunk = 13;
constexpr int kSamples = 128 * 100;
constexpr int kKvBytes = 8 * 128 * 2;
constexpr int kPrompt = 512;
constexpr int kCapacity = 1024;
constexpr int kSeconds = 38;
constexpr int kTile = 4;
constexpr int kAudioRows = kSeconds * kChunk;
constexpr uint16_t kMask = 0xc61c;  // finite -9984 in BF16

bool matches(const bm_shape_t& s, Shape dims) {
  return s.num_dims == static_cast<int>(dims.size()) &&
         std::equal(dims.begin(), dims.end(), s.dims);
}

bool signature(Net n, int inputs, int outputs, int stages, bm_data_type_t in = BM_BFLOAT16,
               bool argmax = false) {
  if (!n || !n->name || n->is_dynamic || !supported_cores(n->core_num) || n->addr_mode != ADDR_MODE_IO_TAG ||
      !n->stages || n->input_num != inputs || n->output_num != outputs || n->stage_num != stages ||
      !n->input_dtypes || !n->output_dtypes)
    return false;
  for (int i = 0; i < inputs; ++i)
    if (n->input_dtypes[i] != in) return false;
  for (int i = 0; i < outputs; ++i) {
    auto type = BM_BFLOAT16;
    if (argmax && i == n->core_num) type = BM_FLOAT32;
    if (argmax && i == n->core_num + 1) type = BM_INT32;
    if (n->output_dtypes[i] != type) return false;
  }
  for (int i = 0; i < stages; ++i)
    if (!n->stages[i].input_shapes || !n->stages[i].output_shapes) return false;
  return true;
}

// A stage is selected by its complete runtime shapes, never by combine order.
int stage(Net n, int input, int dim, int length) {
  for (int s = 0; s < n->stage_num; ++s) {
    const auto& shape = n->stages[s].input_shapes[input];
    if (shape.num_dims > dim && shape.dims[dim] == length) return s;
  }
  return -1;
}

int bucket(int n, Shape sizes) {
  for (int size : sizes)
    if (n <= size) return size;
  return 0;
}

uint16_t bf16(float x) {
  uint32_t bits;
  std::memcpy(&bits, &x, sizeof(bits));
  return static_cast<uint16_t>((bits + 0x7fff + ((bits >> 16) & 1)) >> 16);
}

Mem slice(Mem base, unsigned off, unsigned size) {
  return bm_mem_from_device(base.u.device.device_addr + off, size);
}

struct Call {
  Net net;
  const bm_stage_info_t& layout;
  bm_tensor_t in[10]{}, out[7]{};
  int ni = 0, no = 0;

  Call(Net net, int index) : net(net), layout(net->stages[index]) {}
  void input(Mem m) {
    bmrt_tensor_with_device(&in[ni], m, net->input_dtypes[ni], layout.input_shapes[ni]);
    ++ni;
  }
  void output(Mem m) {
    bmrt_tensor_with_device(&out[no], m, net->output_dtypes[no], layout.output_shapes[no]);
    ++no;
  }
};
}  // namespace

struct AsrEngine::Impl {
  LaunchPlan plan_;
  std::mutex mu;
  std::string error;
  bm_handle_t dev = nullptr;
  void* rt = nullptr;
  Net conv = nullptr, audio = nullptr, embed = nullptr, head = nullptr;
  std::array<Net, kGroups> pf{}, dec{};
  int hidden = 0, channels = 0, vocab = 0, end = -1;
  int length = 0, chunks = 0, offset = 0;
  bool ready = false, fault = false;
  int shards = 0, shard_width = 0;
  Mem logits[kMaxCores]{}, mel{}, encoded{}, features{}, mask{}, ids{}, scores{}, indices{}, cosine{},
      sine{}, kv{};
  Mem states[2]{}, table{};
  int last_token = 0;
  std::vector<Mem> owned;
  std::vector<uint16_t> host_mask;
  std::array<int32_t, kPrompt> prompt{};

  ~Impl() {
    if (dev) plan_.sync(dev);
    for (auto m : owned) bm_free_device(dev, m);
    if (rt) {
      try {
        bmrt_destroy(rt);
      } catch (...) { /* BMRT may throw shrinking shared memory. */
      }
    }
  }

  bool fail(const std::string& message) {
    error = message;
    return false;
  }
  bool hardware(const std::string& message) {
    fault = true;
    return fail(message);
  }
  bool sync() { return plan_.sync(dev) == BM_SUCCESS || hardware("ASR sync failed"); }
  bool run(Call& c) {
    if (c.ni != c.net->input_num || c.no != c.net->output_num ||
        !plan_.launch(rt, c.net->name, c.in, c.ni, c.out, c.no, true, false))
      return hardware(std::string("ASR launch failed: ") + c.net->name);
    return true;
  }
  bool upload(Mem dst, const void* data, unsigned bytes) {
    return bm_memcpy_s2d_partial(dev, dst, const_cast<void*>(data), bytes) == BM_SUCCESS ||
           hardware("ASR input upload failed");
  }
  bool alloc(Mem& m, unsigned size) {
    if (bm_malloc_device_byte_heap_mask(dev, &m, 3, size) != BM_SUCCESS)
      return fail("ASR ION allocation failed");
    owned.push_back(m);
    return true;
  }

  bool check_group(Net net, int count, bool decode) {
    if (!signature(net, decode ? 4 + count : 4, 1 + count, 4)) return false;
    for (int size :
         decode ? std::array<int, 4>{256, 512, 768, 1024} : std::array<int, 4>{96, 160, 288, 512}) {
      int i = stage(net, decode ? 4 : 0, 1, size);
      if (i < 0) return false;
      auto* x = net->stages[i].input_shapes;
      auto* y = net->stages[i].output_shapes;
      const int n = decode ? 1 : size;
      if (!matches(x[0], {1, n, hidden}) || !matches(y[0], {1, n, hidden}) ||
          !matches(x[1], {1, n, 1, 128}) || !matches(x[2], {1, n, 1, 128}) ||
          !matches(x[3], {1, 1, n, decode ? size + 1 : n}))
        return false;
      for (int j = 0; j < count; ++j) {
        if (decode && !matches(x[4 + j], {1, size, 8, 128})) return false;
        if (!matches(y[1 + j], {1, n, 8, 128})) return false;
      }
    }
    return true;
  }

  bool discover() {
    conv = bmrt_get_network_info(rt, "asr_conv");
    audio = bmrt_get_network_info(rt, "asr_audio");
    embed = bmrt_get_network_info(rt, "asr_embed");
    head = bmrt_get_network_info(rt, "asr_lm");
    shards = plan_.cores();
    shard_width = kVocab / shards;
    if (!signature(conv, 1, 1, 1, BM_FLOAT32) || !signature(audio, 2, 1, 5) ||
        !signature(embed, 1, 1, 1, BM_INT32) || !signature(head, 1, shards + 2, 1, BM_BFLOAT16, true))
      return fail("expected Qwen3-ASR static IO_TAG graphs");
    hidden = head->stages[0].input_shapes[0].dims[2];
    if (hidden != 1024 && hidden != 2048) return fail("unsupported ASR hidden size");
    channels = hidden == 1024 ? 896 : 1024;
    if (!matches(head->stages[0].input_shapes[0], {1, 1, hidden}) ||
        !matches(head->stages[0].output_shapes[shards], {1, shards}) ||
        !matches(head->stages[0].output_shapes[shards + 1], {1, shards}) ||
        !matches(conv->stages[0].input_shapes[0], {kTile, 1, 128, 100}) ||
        !matches(conv->stages[0].output_shapes[0], {1, kTile * kChunk, channels}))
      return fail("incompatible ASR head or convolution");
    for (int i = 0; i < shards; ++i)
      if (!matches(head->stages[0].output_shapes[i], {1, shard_width}))
        return fail("incompatible ASR vocabulary projection");
    if (!matches(embed->stages[0].input_shapes[0], {1, kPrompt}) ||
        !matches(embed->stages[0].output_shapes[0], {1, kPrompt, hidden}))
      return fail("incompatible ASR embedding");
    // The only coefficient is the unquantized, row-major BF16 gather table.
    // It belongs to BMRT and remains resident until the model is destroyed.
    int count = 0;
    const auto* weights = bmrt_get_coeff_info(rt, embed->name, 0, &count);
    if (!weights || count != 1 || weights->device_mem.size != unsigned(kVocab * hidden * 2))
      return fail("incompatible ASR embedding table");
    table = weights->device_mem;
    for (int seconds : {5, 10, 20, 30, 38}) {
      int n = seconds * kChunk, i = stage(audio, 0, 1, n);
      if (i < 0 || !matches(audio->stages[i].input_shapes[0], {1, n, channels}) ||
          !matches(audio->stages[i].input_shapes[1], {1, 1, n, n}) ||
          !matches(audio->stages[i].output_shapes[0], {1, n, hidden}))
        return fail("incompatible ASR encoder bucket");
    }
    for (int i = 0; i < kGroups; ++i) {
      pf[i] = bmrt_get_network_info(rt, ("asr_pf" + std::to_string(i)).c_str());
      dec[i] = bmrt_get_network_info(rt, ("asr_dec" + std::to_string(i)).c_str());
      const int count = 2 * std::min(3, kLayers - 3 * i);
      if (!check_group(pf[i], count, false) || !check_group(dec[i], count, true))
        return fail("incompatible ASR decoder group " + std::to_string(i));
    }
    return true;
  }

  bool buffers() {
    owned.reserve(16);
    constexpr int padded = (kSeconds + kTile - 1) / kTile * kTile;
    host_mask.resize(kPrompt * kPrompt);
    if (!alloc(mel, padded * kSamples * sizeof(float)) ||
        !alloc(features, padded * kChunk * channels * 2) ||
        !alloc(encoded, kAudioRows * hidden * 2) || !alloc(states[0], kPrompt * hidden * 2) ||
        !alloc(states[1], kPrompt * hidden * 2) || !alloc(mask, kPrompt * kPrompt * 2) ||
        !alloc(ids, kPrompt * 4) || !alloc(scores, 4 * shards) || !alloc(indices, 4 * shards) ||
        !alloc(cosine, kCapacity * 256) || !alloc(sine, kCapacity * 256) ||
        !alloc(kv, 2 * kLayers * kCapacity * kKvBytes))
      return false;
    // Use independent, page-aligned IO buffers and default BMRT scratch.
    // Packed outputs with shared scratch hung this graph on CV84X6.
    for (int i = 0; i < shards; ++i)
      if (!alloc(logits[i], shard_width * 2)) return false;
    // Positions are identical in all M-RoPE planes for one unpadded prompt.
    std::vector<uint16_t> c(kCapacity * 128), s(c.size());
    for (int i = 0; i < 64; ++i) {
      double inv = std::pow(1.e6, -i / 64.);
      for (int j = 0; j < kCapacity; ++j) {
        int at = j * 128 + i;
        c[at] = c[at + 64] = bf16(std::cos(j * inv));
        s[at] = s[at + 64] = bf16(std::sin(j * inv));
      }
    }
    if (!upload(cosine, c.data(), c.size() * 2) || !upload(sine, s.data(), s.size() * 2))
      return false;
    return reset();
  }

  bool reset() {
    length = chunks = 0;
    // Masked NaNs can still poison attention. Cover every row a wider
    // decode stage may read, even after an interrupted transcription.
    return (bm_memset_device_ext(dev, &aux::kZero, 1, kv) == BM_SUCCESS && sync()) ||
           hardware("ASR KV clear failed");
  }

  bool encode(const float* samples, int count, const int32_t* offsets) {
    chunks = length = 0;
    if (!ready || fault) return fail("ASR engine unavailable");
    if (!count) return true;
    if (!samples || !offsets || count < 0 || count > kSeconds || offsets[0] < 0 ||
        offsets[0] > kPrompt - kChunk * count)
      return fail("invalid ASR chunks or audio offset");
    for (int i = 1; i < count; ++i)
      if (offsets[i] != offsets[0] + i * kChunk) return fail("nonconsecutive ASR offsets");
    int tiled = (count + kTile - 1) / kTile * kTile;
    unsigned stride = kSamples * sizeof(float);
    if (!upload(mel, samples, count * stride)) return false;
    if (count < tiled &&
        bm_memset_device_ext(dev, &aux::kZero, 1,
                             slice(mel, count * stride, (tiled - count) * stride)) != BM_SUCCESS)
      return hardware("ASR mel tail clear failed");
    int rows = bucket(count, {5, 10, 20, 30, 38}) * kChunk;
    int written = tiled * kChunk;
    if (written < rows &&
        bm_memset_device_ext(
            dev, &aux::kZero, 1,
            slice(features, written * channels * 2, (rows - written) * channels * 2)) != BM_SUCCESS)
      return hardware("ASR feature tail clear failed");
    for (int r = 0; r < rows; ++r) {
      auto* row = host_mask.data() + r * rows;
      std::fill_n(row, count * kChunk, 0);
      std::fill(row + count * kChunk, row + rows, kMask);
    }
    if (!upload(mask, host_mask.data(), rows * rows * 2) || !sync()) return false;
    for (int i = 0; i < tiled; i += kTile) {
      Call tile(conv, 0);
      tile.input(slice(mel, i * stride, kTile * stride));
      tile.output(slice(features, i * kChunk * channels * 2, kTile * kChunk * channels * 2));
      if (!run(tile)) return false;
    }
    Call enc(audio, stage(audio, 0, 1, rows));
    enc.input(features);
    enc.input(mask);
    enc.output(encoded);
    if (!run(enc) || !sync()) return false;
    chunks = count;
    offset = offsets[0];
    return true;
  }

  int step(const int32_t* input, int n, bool prefill) {
    if (!ready || fault) return fail("ASR engine unavailable"), -1;
    int pos = prefill ? 0 : length;
    if (prefill) {
      length = 0;
      if (!input || n <= 0 || n > kPrompt || (chunks && offset + chunks * kChunk > n))
        return fail("invalid ASR prompt or audio range"), -1;
      std::fill(prompt.begin(), prompt.end(), 0);
      for (int i = 0; i < n; ++i) {
        if (!valid(input[i])) return fail("ASR token outside vocabulary"), -1;
        prompt[i] = input[i];
      }
      if (!upload(ids, prompt.data(), sizeof(prompt))) return -1;
    } else if (length <= 0 || length >= kCapacity - 1) {
      return fail("ASR cache empty or full"), -1;
    }
    const int rows = prefill ? bucket(n, {96, 160, 288, 512}) : 1;
    const int window = prefill ? 0 : bucket(pos + 1, {256, 512, 768, 1024});
    if (prefill) {
      // Give padding queries a finite diagonal as well. Real rows are causal.
      for (int i = 0; i < rows; ++i) {
        auto* row = host_mask.data() + i * rows;
        std::fill_n(row, i + 1, 0);
        std::fill(row + i + 1, row + rows, kMask);
      }
    } else {
      std::fill_n(host_mask.data(), pos, 0);
      std::fill(host_mask.data() + pos, host_mask.data() + window, kMask);
      host_mask[window] = 0;  // the current token follows the cached rows
    }
    if (!upload(mask, host_mask.data(), rows * (window + rows) * 2)) return -1;
    if (prefill) {
      Call lookup(embed, 0);
      lookup.input(ids);
      lookup.output(states[0]);
      if (!run(lookup)) return -1;
    }
    if (prefill && chunks) {
      if (!sync()) return -1;
      if (bm_memcpy_d2d_byte(dev, states[0], offset * hidden * 2, encoded, 0,
                             chunks * kChunk * hidden * 2) != BM_SUCCESS)
        return hardware("ASR audio splice failed"), -1;
      if (!sync()) return -1;
      chunks = 0;
    }
    for (int i = 0; i < kGroups; ++i) {
      Net net = prefill ? pf[i] : dec[i];
      Call group(net, prefill ? stage(net, 0, 1, rows) : stage(net, 4, 1, window));
      group.input(!prefill && i == 0 ? slice(table, last_token * hidden * 2, hidden * 2)
                                     : states[i % 2]);
      group.input(slice(cosine, pos * 256, rows * 256));
      group.input(slice(sine, pos * 256, rows * 256));
      group.input(mask);
      group.output(states[(i + 1) % 2]);
      for (int j = 0; j < net->output_num - 1; ++j) {
        // No per-layer copy. Each new row lands directly in the next
        // step's history. The current slot in the input is masked.
        const unsigned base = (i * 6 + j) * kCapacity * kKvBytes;
        if (!prefill) group.input(slice(kv, base, window * kKvBytes));
        group.output(slice(kv, base + pos * kKvBytes, rows * kKvBytes));
      }
      if (!run(group)) return -1;
    }
    Call lm(head, 0);
    lm.input(slice(states[kGroups % 2], (n - 1) * hidden * 2, hidden * 2));
    // The vocabulary slabs stay in ION. Local indices fit the TPU
    // reduction and a strict comparison preserves the first index on ties.
    for (int i = 0; i < shards; ++i) lm.output(logits[i]);
    lm.output(scores);
    lm.output(indices);
    if (!run(lm) || !sync()) return -1;
    struct Candidates {
      float scores[kMaxCores];
      int32_t indices[kMaxCores];
    } top;
    if (bm_memcpy_d2s(dev, top.scores, scores) != BM_SUCCESS ||
        bm_memcpy_d2s(dev, top.indices, indices) != BM_SUCCESS)
      return hardware("cannot read ASR argmax"), -1;
    int winner = 0;
    for (int i = 0; i < shards; ++i) {
      if (!std::isfinite(top.scores[i]) || top.indices[i] < 0 || top.indices[i] >= shard_width)
        return hardware("invalid ASR argmax candidate"), -1;
      if (top.scores[i] > top.scores[winner]) winner = i;
    }
    const int result = winner * shard_width + top.indices[winner];
    if (!valid(result)) return hardware("invalid ASR argmax result"), -1;
    last_token = result;
    length = pos + n;
    return result;
  }

  bool valid(int id) const { return id >= 0 && id < kVocab && (vocab <= 0 || id < vocab); }
};

AsrEngine::AsrEngine() : impl_(new Impl()) {}
AsrEngine::~AsrEngine() { delete impl_; }

bool AsrEngine::load(const std::string& model_path, int dev_id) {
  return load_with_cores(model_path, dev_id, {});
}

bool AsrEngine::load_with_cores(const std::string& model_path, int dev_id, CoreOptions cores) {
  auto& e = *impl_;
  std::lock_guard<std::mutex> lock(e.mu);
  if (e.dev) return e.fail("ASR device already open");
  e.dev = cv84x6::open_device(dev_id, e.plan_, cores);
  if (!e.dev) return e.fail("cannot open ASR device with requested core_list");
  e.rt = bmrt_create(e.dev);
  if (!e.rt) return e.fail("ASR runtime creation failed");
  // Use BMRT's default scratch allocator. Weight sharing is encoded
  // directly in the combined model and needs no runtime flags.
  if (!bmrt_load_bmodel(e.rt, model_path.c_str())) return e.fail("ASR bmodel load failed");
  if (!e.plan_.inspect(e.rt)) return e.fail("inconsistent ASR core count");
  if (!e.discover() || !e.buffers()) return false;
  e.ready = true;
  return true;
}

bool AsrEngine::forward_audio(const float* feats, int n, const int32_t* offsets) {
  std::lock_guard<std::mutex> lock(impl_->mu);
  return impl_->encode(feats, n, offsets);
}
int AsrEngine::forward_first(const int32_t* ids, int n) {
  std::lock_guard<std::mutex> lock(impl_->mu);
  return impl_->step(ids, n, true);
}
int AsrEngine::forward_next() {
  std::lock_guard<std::mutex> lock(impl_->mu);
  return impl_->step(nullptr, 1, false);
}
void AsrEngine::clear() {
  std::lock_guard<std::mutex> lock(impl_->mu);
  if (impl_->ready && !impl_->fault) impl_->reset();
}
void AsrEngine::set_vocab(int vocab, int im_end) {
  std::lock_guard<std::mutex> lock(impl_->mu);
  impl_->vocab = vocab;
  impl_->end = im_end;
}

int AsrEngine::seq_len() const { return kCapacity; }
int AsrEngine::max_input_length() const { return kPrompt; }
int AsrEngine::audio_length() const { return 100; }
int AsrEngine::tokens_per_chunk() const { return kChunk; }
int AsrEngine::hidden_size() const { return impl_->hidden; }
int AsrEngine::num_layers() const { return kLayers; }
int AsrEngine::im_end_id() const { return impl_->end; }
int AsrEngine::vocab_size() const { return impl_->vocab; }
std::string AsrEngine::last_error() const {
  std::lock_guard<std::mutex> lock(impl_->mu);
  return impl_->error;
}
}  // namespace cv84x6
