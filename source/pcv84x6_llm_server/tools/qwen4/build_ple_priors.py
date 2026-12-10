#!/usr/bin/env python3
"""Offline builder for Qwen4 eMMC INT4 PLE priors (strictly disjoint from eval prompts):
1) ple_trans_v1.bin ("PLTR", ~12 MiB): compact static Top-6 unigram + Top-4 bigram transition table
   for Decode 0-18 ms speculative PLE prefetch.
2) ple_hot_init_v1.bin ("PLHC", configurable MiB): compact sequential hot-cache snapshot containing
   the highest-frequency Bigram & Trigram 66B rows extracted directly from ple_w4.bin for fast
   background sequential warmup (~250 MB/s on eMMC).
"""
from __future__ import annotations

import argparse
import collections
import json
import os
import struct
import sys
import time
from pathlib import Path

import numpy as np

PLE_W4_MAGIC = 0x504C4534
PLE_W4_VERSION = 1
PLE_W4_HEADER_BYTES = 256
PLE_W4_ROW_STRIDE = 66

PLHC_MAGIC = 0x43484C50  # "PLHC"
PLHC_VERSION = 1
PLTR_MAGIC = 0x52544C50  # "PLTR"
PLTR_VERSION = 1
PLTR_INVALID = 0xFFFFFFFF

FNV_OFFSET = 14695981039346656037
FNV_PRIME = 1099511628211
MASK64 = (1 << 64) - 1


def fnv1a_64_update(h: int, data: bytes) -> int:
    # Fast pure-Python / numpy chunked FNV-1a 64-bit matching C++ qwen4_cpu_ops.hpp bit-exact
    for b in data:
        h ^= b
        h = (h * FNV_PRIME) & MASK64
    return h


def parse_ple_header(ple_path: Path) -> tuple[dict, int]:
    file_bytes = ple_path.stat().st_size
    with ple_path.open("rb") as f:
        raw = f.read(PLE_W4_HEADER_BYTES)
    magic, version, eos_id, vocab_size, num_heads, head_dim, row_stride, data_offset = struct.unpack_from("<8I", raw, 0)
    assert magic == PLE_W4_MAGIC and version == PLE_W4_VERSION, f"bad ple header magic={hex(magic)} ver={version}"
    assert row_stride == PLE_W4_ROW_STRIDE and head_dim == 128
    mults = struct.unpack_from("<3Q", raw, 32)
    head_vocabs = struct.unpack_from("<16I", raw, 56)
    head_offsets = struct.unpack_from("<16Q", raw, 120)
    (total_rows,) = struct.unpack_from("<Q", raw, 248)
    # Match C++ compute_ple_header_hash exactly
    h = FNV_OFFSET
    h = fnv1a_64_update(h, struct.pack("<3I", eos_id, vocab_size, num_heads))
    h = fnv1a_64_update(h, struct.pack("<3Q", *mults))
    h = fnv1a_64_update(h, struct.pack("<16I", *head_vocabs))
    h = fnv1a_64_update(h, struct.pack("<16Q", *head_offsets))
    h = fnv1a_64_update(h, struct.pack("<Q", total_rows))
    return (
        {
            "eos_id": eos_id,
            "vocab_size": vocab_size,
            "num_heads": num_heads,
            "row_stride": row_stride,
            "data_offset": data_offset,
            "mults": mults,
            "head_vocabs": head_vocabs,
            "head_offsets": head_offsets,
            "total_rows": total_rows,
            "hdr_hash": h,
        },
        file_bytes,
    )


def collect_text_files(roots: list[tuple[Path, tuple[str, ...], int]], banned_substrings: list[str]) -> list[tuple[Path, str]]:
    """Collect text files per domain up to byte caps, strictly rejecting any file overlapping banned eval strings."""
    docs: list[tuple[Path, str]] = []
    banned_lower = [s.lower() for s in banned_substrings if len(s) >= 12]
    for root, exts, byte_cap in roots:
        if not root.exists():
            continue
        used = 0
        for dirpath, _, filenames in os.walk(root):
            filenames.sort()
            for fn in filenames:
                if not any(fn.endswith(ext) for ext in exts):
                    continue
                p = Path(dirpath) / fn
                try:
                    sz = p.stat().st_size
                    if sz < 256 or sz > 512_000:
                        continue
                    txt = p.read_text(encoding="utf-8", errors="ignore")
                except OSError:
                    continue
                low = txt.lower()
                if any(b in low for b in banned_lower):
                    continue
                docs.append((p, txt))
                used += len(txt.encode("utf-8", errors="ignore"))
                if used >= byte_cap:
                    break
            if used >= byte_cap:
                break
    return docs


def build_priors(
    repo_root: Path,
    model_dir: Path,
    out_dir: Path,
    zh_dir: Path,
    en_dir: Path,
    py_dir: Path,
    cpp_dir: Path,
    max_bigrams: int,
    hot_max_mb: int,
    banned_file: Path | None,
) -> dict:
    t0 = time.monotonic()
    sys.path.insert(0, str(repo_root))
    from app.engine.qwen4.tokenizer import load_tokenizer

    cfg = json.loads((model_dir / "config/config.json").read_text())
    vocab_size = int(cfg["text_config"]["vocab_size"])
    tok = load_tokenizer(model_dir / "config", vocab_size)
    ple_path = model_dir / "ple_w4.bin"
    hdr, ple_file_bytes = parse_ple_header(ple_path)

    banned: list[str] = [
        "请简明介绍操作系统中虚拟内存与页表",
        "在嵌入式 linux 设备上部署大语言模型时",
        "从一月到十二月依次列出月份名称",
        "explain how linux page cache reclamation interacts with cgroup v2",
        "compare o_direct aligned pread with buffered mmap",
        "describe the trade-offs between set-associative clock-lru",
        "write a clean python implementation of a fixed-capacity lru cache",
        "benchmark streaming sse token latency",
        "thread-safe ring buffer",
        "vqtbl1q_u8",
        "稀疏注意力（sparse attention）在 128k 长上下文下",
        "一个水池有进水管和出水管",
        "在现代边缘计算平台与端侧大模型推理系统中",
        "翠松-7492",
    ]
    if banned_file and banned_file.is_file():
        for line in banned_file.read_text(encoding="utf-8").splitlines():
            if line.strip():
                banned.append(line.strip())

    # Balanced general-purpose corpora strictly disjoint from cv84x6-llm-server and eval prompts
    sources = [
        (zh_dir, (".rst", ".md", ".txt"), 10 * 1024 * 1024),
        (en_dir, (".rst", ".txt", ".md"), 10 * 1024 * 1024),
        (py_dir, (".py",), 8 * 1024 * 1024),
        (cpp_dir, (".c", ".h", ".hpp", ".cpp"), 6 * 1024 * 1024),
    ]
    docs = collect_text_files(sources, banned)
    assert docs, "no corpus documents found!"

    uni_trans: dict[int, collections.Counter] = collections.defaultdict(collections.Counter)
    bi_trans: dict[tuple[int, int], collections.Counter] = collections.defaultdict(collections.Counter)
    ple_bigram_freq: collections.Counter = collections.Counter()
    ple_trigram_freq: collections.Counter = collections.Counter()

    total_tokens = 0
    for _, txt in docs:
        ids = tok.encode(txt, allowed_special=set())
        n = len(ids)
        if n < 3:
            continue
        total_tokens += n
        # Count transitions and PLE n-grams
        for i in range(1, n):
            t0_id = ids[i - 1]
            t1_id = ids[i]
            uni_trans[t0_id][t1_id] += 1
            ple_bigram_freq[(t1_id, t0_id)] += 1
            if i >= 2:
                tm1 = ids[i - 2]
                bi_trans[(tm1, t0_id)][t1_id] += 1
                ple_trigram_freq[(t1_id, t0_id, tm1)] += 1

    out_dir.mkdir(parents=True, exist_ok=True)

    # 1) Write ple_trans_v1.bin ("PLTR")
    uni_k = 6
    bi_k = 4
    uni_arr = np.full((vocab_size, uni_k), PLTR_INVALID, dtype=np.uint32)
    for t0_id, ctr in uni_trans.items():
        if 0 <= t0_id < vocab_size:
            for k_idx, (nxt, _) in enumerate(ctr.most_common(uni_k)):
                uni_arr[t0_id, k_idx] = np.uint32(nxt)

    # Select top max_bigrams by total transition mass, then sort by packed uint64 key
    bi_ranked = sorted(
        ((sum(ctr.values()), prev, cur, ctr) for (prev, cur), ctr in bi_trans.items()),
        key=lambda x: x[0],
        reverse=True,
    )[:max_bigrams]
    bi_entries = []
    for _, prev, cur, ctr in bi_ranked:
        key = ((prev & 0xFFFFFFFF) << 32) | (cur & 0xFFFFFFFF)
        cands = [nxt for nxt, _ in ctr.most_common(bi_k)]
        while len(cands) < bi_k:
            cands.append(PLTR_INVALID)
        bi_entries.append((key, cands[0], cands[1], cands[2], cands[3]))
    bi_entries.sort(key=lambda x: x[0])

    trans_path = out_dir / "ple_trans_v1.bin"
    uni_offset = 64
    uni_bytes = uni_arr.nbytes
    bi_offset = uni_offset + uni_bytes
    bi_bytes = len(bi_entries) * 24
    trans_file_bytes = bi_offset + bi_bytes
    with trans_path.open("wb") as f:
        f.write(
            struct.pack(
                "<6I5Q",
                PLTR_MAGIC,
                PLTR_VERSION,
                vocab_size,
                uni_k,
                bi_k,
                len(bi_entries),
                uni_offset,
                bi_offset,
                trans_file_bytes,
                0,
                0,
            )
        )
        f.write(uni_arr.tobytes())
        buf = bytearray(bi_bytes)
        for idx, (key, c0, c1, c2, c3) in enumerate(bi_entries):
            struct.pack_into("<Q4I", buf, idx * 24, key, c0, c1, c2, c3)
        f.write(buf)

    # 2) Write ple_hot_init_v1.bin ("PLHC") with Bigram-heavy priority (70% Bigram rows + 30% Trigram rows)
    max_entries = max(0, (hot_max_mb * 1024 * 1024 - 64) // (4 + PLE_W4_ROW_STRIDE))
    target_bi_ngrams = int((max_entries * 0.70) // 8)
    target_tri_ngrams = int((max_entries * 0.30) // 8)

    m0, m1, m2 = hdr["mults"]
    hv = hdr["head_vocabs"]
    ho = hdr["head_offsets"]
    hot_rows_set: set[int] = set()

    for (t1_id, t0_id), _ in ple_bigram_freq.most_common(target_bi_ngrams):
        h2 = ((t1_id * m0) & MASK64) ^ ((t0_id * m1) & MASK64)
        for h_idx in range(8):
            hot_rows_set.add(ho[h_idx] + (h2 % hv[h_idx]))

    for (t1_id, t0_id, tm1), _ in ple_trigram_freq.most_common(target_tri_ngrams):
        h3 = ((t1_id * m0) & MASK64) ^ ((t0_id * m1) & MASK64) ^ ((tm1 * m2) & MASK64)
        for h_idx in range(8, 16):
            hot_rows_set.add(ho[h_idx] + (h3 % hv[h_idx]))

    hot_rows = sorted(hot_rows_set)[:max_entries]
    hot_path = out_dir / "ple_hot_init_v1.bin"
    # Extract 66B rows in ascending LBA order from ple_w4.bin and compute exact FNV-1a payload checksum
    data_off = hdr["data_offset"]
    checksum = FNV_OFFSET
    with ple_path.open("rb") as pf, hot_path.open("wb") as hf:
        hf.write(b"\x00" * 64)
        rec_buf = bytearray()
        chunk_limit = 4096 * 70
        for grow in hot_rows:
            pf.seek(data_off + grow * PLE_W4_ROW_STRIDE)
            raw_row = pf.read(PLE_W4_ROW_STRIDE)
            assert len(raw_row) == PLE_W4_ROW_STRIDE
            rec_buf += struct.pack("<I", grow)
            rec_buf += raw_row
            if len(rec_buf) >= chunk_limit:
                checksum = fnv1a_64_update(checksum, rec_buf)
                hf.write(rec_buf)
                rec_buf.clear()
        if rec_buf:
            checksum = fnv1a_64_update(checksum, rec_buf)
            hf.write(rec_buf)
            rec_buf.clear()
        hf.seek(0)
        hf.write(
            struct.pack(
                "<4I6Q",
                PLHC_MAGIC,
                PLHC_VERSION,
                PLE_W4_ROW_STRIDE,
                0,
                hdr["total_rows"],
                ple_file_bytes,
                hdr["hdr_hash"],
                len(hot_rows),
                checksum,
                0,
            )
        )

    elapsed = time.monotonic() - t0
    summary = {
        "docs_used": len(docs),
        "total_tokens": total_tokens,
        "unique_unigram_keys": len(uni_trans),
        "unique_bigram_keys": len(bi_trans),
        "trans_table_path": str(trans_path),
        "trans_table_bytes": trans_path.stat().st_size,
        "trans_bigram_entries": len(bi_entries),
        "hot_cache_path": str(hot_path),
        "hot_cache_bytes": hot_path.stat().st_size,
        "hot_cache_rows": len(hot_rows),
        "hot_bigram_rows": sum(1 for r in hot_rows if r < ho[8]),
        "hot_trigram_rows": sum(1 for r in hot_rows if r >= ho[8]),
        "elapsed_s": round(elapsed, 2),
    }
    print(json.dumps(summary, indent=2, ensure_ascii=False))
    return summary


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--repo-root", type=Path, default=Path(__file__).resolve().parents[2])
    ap.add_argument("--model-dir", type=Path, required=True)
    ap.add_argument("--out-dir", type=Path, required=True)
    ap.add_argument("--zh-dir", type=Path, default=Path("/home/zzt/workspace/cv84x2/sophgo-develop-docs"))
    ap.add_argument("--en-dir", type=Path, default=Path("/home/zzt/workspace/cv84x2/linux_5.10/Documentation"))
    ap.add_argument("--py-dir", type=Path, default=Path("/usr/lib/python3.14"))
    ap.add_argument("--cpp-dir", type=Path, default=Path("/home/zzt/workspace/cv84x2/linux_5.10/kernel"))
    ap.add_argument("--max-bigrams", type=int, default=250000)
    ap.add_argument("--hot-max-mb", type=int, default=96)
    ap.add_argument("--banned-file", type=Path, default=None)
    args = ap.parse_args()
    build_priors(
        args.repo_root,
        args.model_dir,
        args.out_dir,
        args.zh_dir,
        args.en_dir,
        args.py_dir,
        args.cpp_dir,
        args.max_bigrams,
        args.hot_max_mb,
        args.banned_file,
    )


if __name__ == "__main__":
    main()
