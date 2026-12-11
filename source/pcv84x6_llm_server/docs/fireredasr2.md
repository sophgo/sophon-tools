# FireRedASR2-AED on CV84X6 (BM1684X2)

## 1. Architecture Overview

`FireRedASR2-AED` (1.17B parameters: 16-layer Conformer Encoder + 16-layer Transformer Decoder, `d_model=1280`, `n_head=20`, `vocab=8667`) is adapted to CV84X6 (`bm1684x2`, 4-core TPU, `tpu-mlir:1.30.2-38`) with zero PyTorch / `torchaudio` / `kaldiio` / `kaldi_native_fbank` / `sentencepiece` runtime dependencies on the board.

### Multi-Bucket Static 4-Core Pipeline

| Network | Stages (4-core static, `addr_mode=io_tag`) | Quantization (Recommended) | Weight Sharing | Role |
|---|---|---|---|---|
| `encoder_0` | `T_in ∈ {515, 1027, 2051, 3075}` → `T_enc ∈ {128, 256, 512, 768}` | `BF16` | 100% shared across 4 buckets | `Conv2dSubsampling` + Conformer layers 0–7 |
| `encoder_1` | `T_enc ∈ {128, 256, 512, 768}` | `BF16` | 100% shared across 4 buckets | Conformer layers 8–15 |
| `cross_kv` | `T_enc ∈ {128, 256, 512, 768}` | `BF16` | 100% shared across 4 buckets | Fused one-shot `K` (pre-scaled by $1/\sqrt{d_k}$, transposed `[16,20,64,T_enc]`) & `V` (`[16,20,T_enc,64]`) for all 16 decoder layers |
| `decoder` | `T_enc ∈ {128, 256, 512, 768}`, `max_dec_len=384` | `W8BF16` | 100% shared across 4 buckets | Fused single-step 16-layer Decoder + static Self-Attn KV Cache + LM Head + TPU ArgMax |

### Key Optimizations & Silicon Findings

1. **100% Multi-Bucket Weight Sharing (`host mem size: 0`)**:
   - Each `(net, stage)` is compiled in an isolated directory under the exact same `--model_name` with zero shape-dependent weight constants (`F.pad` in `_rel_shift`, external precomputed sinusoidal `pos_emb`), then combined via `model_tool --combine`.
   - Total combined weight size across all 4 duration buckets (`5s / 10s / 20s / 30s`) is `1,951,604,736 B` (`1.82 GiB`), with `host mem size: 0`.
2. **Fused `CrossKvExport` (-3.15 GiB ION Workspace Reduction)**:
   - Exporting 16 separate layer projections + `Concat` inflated `cross_kv` stage-3 (`T_enc=768`) TPU-MLIR workspace to `1,071.5 MB/core` (`4,087.5 MiB` ION across 4 cores).
   - Fusing all 16 layers into two projections (`Linear(1280, 20480)` for K and V) + single `permute` achieved bit-exact FP32 parity (`0.00e+00`) while cutting `cross_kv` workspace **11.4x** (`1,071.5 MB/core` → `94.4 MB/core`), reducing total board ION footprint from `6,098.4 MiB` down to `2,940.0 MiB` (`2.87 GiB`).
3. **Hybrid `BF16` Encoder + `W8BF16` Decoder (`bm1684x2` `A16MatMul` Finding)**:
   - On `tpu-mlir:1.30.2-38` + `bm1684x2`, `W8BF16` `tpu.A16MatMul(weight_bits=8, q_group_size=64)` produces `NaN` for multi-row Encoder activations (`M >= 128`), while `M = 1` Decoder executes cleanly with zero `NaN`.
   - Keeping the compute-bound Encoder in `BF16` (`34.4 ms` @ 5s, `60.9 ms` @ 10s, `159.7 ms` @ 20s, `314.6 ms` @ 30s) and quantizing the memory-bandwidth-bound autoregressive Decoder to `W8BF16` achieves **164–179 tok/s** (1.5x faster than `BF16` Decoder) with **0.000% CER degradation (`24/24` exact match vs official PyTorch FP32)**.
4. **Native Zero-Copy Runtime (`native/src/firered_asr2_engine.cpp`)**:
   - `BM_RUNTIME_SHARE_MEM` shares the runtime neuron pool across all stages.
   - 4KB-aligned ION `mmap`: Write-Combined (`bm_mem_mmap_device_mem_no_cache` + `dsb sy`) for CPU-written inputs & static KV cache; Cached (`bm_mem_mmap_device_mem` + partial invalidate) for `argmax_id` / `logits` / `new_k` / `new_v`.
   - Load-time zeroing of `past_k` / `past_v` eliminates CV84X6 recycled-ION BF16 NaN (`0x7FC0`) poisoning in masked softmax.
   - Supports greedy TPU ArgMax fast path (`beam_size=1`, default) and exact GNMT beam search (`beam_size <= 8`, via `CV_FIRERED_BEAM_SIZE`).
5. **Pure-NumPy Offline Frontend (`app/engine/firered_asr2_fe.py`)**:
   - Exact Kaldi 80-dim Fbank (`povey` window, `dither=0`, `preemph=0.97`, int16 `× 32768.0` scaling) + binary/text `cmvn.ark` parser + `dict.txt` detokenizer + 100 ms smoothed RMS silence-valley segmenter for audio `> 30s`.
   - Sparse triangular Mel filterbank span dot products (`_sparse_mel_bins`) reduce ARM64 Fbank Mel+Log latency **11.8x** (`234.7 ms` → `19.8 ms` on 30s audio, `0.00e+00` numerical diff).

## 2. Reproducible Export, Compile & Evaluation Commands

### Export Multi-Bucket Static ONNX + FP32 Equivalence Verification

```bash
docker run --rm --name fireredasr2_export \
  -v /path/to/work:/work \
  -v /path/to/cv84x6-llm-server:/repo:ro \
  -u "$(id -u):$(id -g)" \
  tpu-mlir:1.30.2-38 \
  python3 -u /repo/tools/fireredasr2/export_onnx.py \
    --model-dir /work/weights/FireRedASR2-AED \
    --firered-repo /work/FireRedASR2S \
    --out-dir /work/onnx \
    --buckets 128,256,512,768 \
    --max-dec-len 384 \
    --enc-splits 2
```

Verified FP32 equivalence against official PyTorch `FireRedAsrAed`:
- Encoder `max_diff = 1.255e-05`
- Decoder steps 0–5 `max_logit_diff = 2.456e-05` (100% token match)

### Compile & Package 4-Core CV84X6 BModel

```bash
docker run --rm --name fireredasr2_compile \
  -v /path/to/work:/work \
  -v /path/to/cv84x6-llm-server:/repo:ro \
  -u "$(id -u):$(id -g)" \
  tpu-mlir:1.30.2-38 \
  python3 -u /repo/tools/fireredasr2/compile_bmodel.py \
    --onnx-dir /work/onnx \
    --build-dir /work/build_mlir \
    --out-bmodel /work/bmodels/fireredasr2-aed_bf16enc_w8bf16dec_buckets5-30s_bm1684x2_4core_static.bmodel \
    --chip bm1684x2 --num-core 4 --addr-mode io_tag \
    --enc-quantize BF16 --cross-kv-quantize BF16 --dec-quantize W8BF16 \
    --jobs 4 --skip-existing \
    --assets-dir /work/weights/FireRedASR2-AED \
    --package-dir /work/deliverables/fireredasr2-aed
```

### Runtime Environment Knobs

| Variable | Default | Description |
|---|---:|---|
| `CV_FIRERED_BEAM_SIZE` | `1` | `1` = TPU ArgMax greedy fast path (`RTF 0.036–0.045`); `3` = official GNMT beam search |
| `CV_FIRERED_MAX_SEG_S` | `30` | Max single-bucket segment length (clamped to largest bucket capacity) |
| `CV_FIRERED_SOFTMAX_SMOOTHING` | `1.25` | Beam search log-softmax temperature |
| `CV_FIRERED_LENGTH_PENALTY` | `0.6` | GNMT beam search length penalty |
| `CV_FIRERED_EOS_PENALTY` | `1.0` | EOS log-prob scaling factor |

## 3. CV84X6 Board Benchmark Results (`10.42.0.63`, 64GB EVB)

Measured while `qwen4-35b-a3b-128k` (`20.22 GiB` ION) remained live on `:8000` (`9.78 GiB` ION free).

### 3-Way Precision A/B/C Comparison (24-Clip Corpus, 3-Run Median on Duration Benchmarks)

| Candidate | BModel Size | Board ION Delta | Unload Leak | Decoder tok/s (`beam=1`) | 3s RTF | 10s RTF | 20s RTF | 30s RTF | 60s RTF | Exact Match vs PyTorch FP32 (`b1 / b3`) | CER vs Same-Seg PyTorch (`b1 / b3`) |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| `BF16` Full | 2.20 GiB | 3,276.7 MiB | 0 B | 111–118 | 0.0490 | 0.0495 | 0.0557 | 0.0587 | 0.0537 | 23/24 / 24/24 | 0.304% / 0.000% |
| **`BF16-enc + W8BF16-dec` (Delivered)** | **1.87 GiB** | **2,940.0 MiB** | **0 B** | **164–179** | **0.0366** | **0.0359** | **0.0412** | **0.0445** | **0.0412** | **24/24 / 24/24** | **0.000% / 0.000%** |
| `BF16-enc + W4BF16-dec` | 1.69 GiB | 2,759.7 MiB | 0 B | 216–245 | 0.0300 | 0.0290 | 0.0352 | 0.0382 | 0.0345 | 19/24 / 21/24 | 0.507% / 0.254% |

### Per-Stage Latency Breakdown (Delivered `BF16-enc + W8BF16-dec`, `beam=1`, 3-Run Median)

| Benchmark | Duration | Buckets (`T_enc`) | Fbank (ms) | Encoder (ms) | Cross-KV (ms) | Decoder (ms) | Steps / Speed | E2E (ms) | RTF |
|---|---:|---|---:|---:|---:|---:|---:|---:|---:|
| `bench_03s` | 3.94 s | `[128]` | 11.1 | 34.4 | 2.6 | 95.2 | 17t (178.6 tok/s) | 144.3 | **0.0366** |
| `bench_10s` | 9.47 s | `[256]` | 26.1 | 60.9 | 3.4 | 248.9 | 44t (176.8 tok/s) | 340.4 | **0.0359** |
| `bench_20s` | 17.65 s | `[512]` | 58.7 | 159.7 | 6.2 | 503.8 | 85t (168.7 tok/s) | 727.5 | **0.0412** |
| `bench_30s` | 27.51 s | `[768]` | 86.1 | 314.6 | 8.0 | 815.5 | 134t (164.3 tok/s) | 1,225.6 | **0.0445** |
| `bench_60s` | 57.12 s | `[768, 768]` | 177.5 | 629.9 | 15.8 | 1,514.4 | 248t (163.8 tok/s) | 2,353.2 | **0.0412** |

## 4. Deliverables & Suggested `downloader.py` Catalog Entry

Packaged directory: `/mnt/sda2/cv84x6_work/fireredasr2_perf/deliverables/fireredasr2-aed/`

| File | Size (bytes) | MD5 | SHA256 |
|---|---:|---|---|
| `fireredasr2-aed_bf16enc_w8bf16dec_buckets5-30s_bm1684x2_4core_static.bmodel` | `2005950464` | `0a051d9b7ae956942304ed6b0f100109` | `b5cd745a708312050bdec6753e8aa96508e333243014d6ee45c43f74590c67c1` |
| `cmvn.ark` | `1311` | `c628616668d6f596daebb964910df15b` | `6efba6105429d1630c05d818d956bfe4edfad37a04b3b27bb5a029b9adb37945` |
| `dict.txt` | `79172` | `cf0784b54e61658fc7888190aa1058bf` | `1bc613de2112d257e61a349c3e72d1b1a9cf19c33d3ca954197ad2171e5ea07b` |
| `train_bpe1000.model` | `251707` | `0796b591b25cb2beeb0674d85bd765d8` | `473bbc157cb4eade2059b30a3c877a1c29bd50cadbfbed869ae36eeade7fee07` |
| `config.yaml` | `0` | `d41d8cd98f00b204e9800998ecf8427e` | `e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855` |

Registered catalog entry in `app/core/downloader.py` (live on DFSS `open@sophgo.com:/tools/cv84x6_llm_server/fireredasr2-aed/`, since `v0.6.56`):

```python
FIRERED_ASR2_ID = "fireredasr2-aed"
FIRERED_ASR2_PREFIX = f"open@sophgo.com:/tools/cv84x6_llm_server/{FIRERED_ASR2_ID}/"
FIRERED_ASR2_ARTIFACTS = (
    ("fireredasr2-aed_bf16enc_w8bf16dec_buckets5-30s_bm1684x2_4core_static.bmodel",
     2_005_950_464, "0a051d9b7ae956942304ed6b0f100109"),
    ("cmvn.ark", 1_311, "c628616668d6f596daebb964910df15b"),
    ("dict.txt", 79_172, "cf0784b54e61658fc7888190aa1058bf"),
    ("train_bpe1000.model", 251_707, "0796b591b25cb2beeb0674d85bd765d8"),
    ("model-manifest.json", 1_874, "9b16348bfb1754204be733a235959f64"),
)
```
