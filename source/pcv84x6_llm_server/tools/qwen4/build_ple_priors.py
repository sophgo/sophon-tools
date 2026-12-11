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
import atexit
import collections
import ctypes
import json
import mmap
import os
import shutil
import struct
import subprocess
import sys
import tempfile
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

_FAST_FNV_LIB = None
_FAST_FNV_TEMPDIR = None


def _get_fast_fnv1a():
    """Compile a tiny C helper for FNV-1a 64-bit (>200x faster for 512 MB-1 GB priors), with Python fallback."""
    global _FAST_FNV_LIB, _FAST_FNV_TEMPDIR
    if _FAST_FNV_LIB is not None:
        return _FAST_FNV_LIB
    cc = shutil.which("gcc") or shutil.which("cc")
    if not cc:
        _FAST_FNV_LIB = False
        return False
    try:
        td = tempfile.mkdtemp(prefix="ple_fnv_")
        _FAST_FNV_TEMPDIR = td
        atexit.register(lambda d=td: shutil.rmtree(d, ignore_errors=True))
        src = Path(td) / "fnv.c"
        so = Path(td) / "libfnv.so"
        src.write_text(
            "#include <stdint.h>\n"
            "#include <stddef.h>\n"
            "uint64_t fnv1a_update(uint64_t h, const uint8_t* p, size_t n) {\n"
            "  for (size_t i = 0; i < n; ++i) {\n"
            "    h ^= (uint64_t)p[i];\n"
            "    h *= 1099511628211ULL;\n"
            "  }\n"
            "  return h;\n"
            "}\n"
        )
        subprocess.run([cc, "-O3", "-shared", "-fPIC", str(src), "-o", str(so)], check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        lib = ctypes.CDLL(str(so))
        lib.fnv1a_update.argtypes = [ctypes.c_uint64, ctypes.c_void_p, ctypes.c_size_t]
        lib.fnv1a_update.restype = ctypes.c_uint64
        _FAST_FNV_LIB = lib
        return lib
    except Exception:
        _FAST_FNV_LIB = False
        return False


def fnv1a_64_update(h: int, data: bytes | bytearray | memoryview) -> int:
    # Fast C helper (or pure-Python fallback) matching C++ qwen4_cpu_ops.hpp bit-exact
    lib = _get_fast_fnv1a()
    if lib:
        buf = (ctypes.c_ubyte * len(data)).from_buffer(data) if isinstance(data, bytearray) else ctypes.c_char_p(bytes(data))
        return int(lib.fnv1a_update(ctypes.c_uint64(h), buf, ctypes.c_size_t(len(data))))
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
    zh_mb: int = 10,
    en_mb: int = 10,
    py_mb: int = 8,
    cpp_mb: int = 6,
    extra_dirs: list[tuple[Path, int]] | None = None,
    hot_filename: str = "ple_hot_init_v1.bin",
    skip_trans: bool = False,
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
    sources: list[tuple[Path, tuple[str, ...], int]] = [
        (zh_dir, (".rst", ".md", ".txt"), zh_mb * 1024 * 1024),
        (en_dir, (".rst", ".txt", ".md"), en_mb * 1024 * 1024),
        (py_dir, (".py",), py_mb * 1024 * 1024),
        (cpp_dir, (".c", ".h", ".hpp", ".cpp"), cpp_mb * 1024 * 1024),
    ]
    for ed, emb in (extra_dirs or []):
        sources.append((ed, (".rst", ".md", ".txt", ".py", ".c", ".h", ".hpp", ".cpp", ".json", ".yaml"), emb * 1024 * 1024))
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
            if not skip_trans:
                uni_trans[t0_id][t1_id] += 1
            ple_bigram_freq[(t1_id, t0_id)] += 1
            if i >= 2:
                tm1 = ids[i - 2]
                if not skip_trans:
                    bi_trans[(tm1, t0_id)][t1_id] += 1
                ple_trigram_freq[(t1_id, t0_id, tm1)] += 1

    out_dir.mkdir(parents=True, exist_ok=True)

    # 1) Write ple_trans_v1.bin ("PLTR") unless --skip-trans
    trans_path = out_dir / "ple_trans_v1.bin"
    bi_entries = []
    if not skip_trans:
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
        for _, prev, cur, ctr in bi_ranked:
            key = ((prev & 0xFFFFFFFF) << 32) | (cur & 0xFFFFFFFF)
            cands = [nxt for nxt, _ in ctr.most_common(bi_k)]
            while len(cands) < bi_k:
                cands.append(PLTR_INVALID)
            bi_entries.append((key, cands[0], cands[1], cands[2], cands[3]))
        bi_entries.sort(key=lambda x: x[0])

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

    # 2) Write hot-cache prior ("PLHC", 96 MB..1024 MB) with Bigram-heavy priority (70% Bigram + 30% Trigram)
    max_entries = max(0, (hot_max_mb * 1024 * 1024 - 64) // (4 + PLE_W4_ROW_STRIDE))
    target_bi_rows = int(max_entries * 0.70)
    target_tri_rows = max_entries - target_bi_rows

    m0, m1, m2 = hdr["mults"]
    hv = hdr["head_vocabs"]
    ho = hdr["head_offsets"]
    bi_rows_set: set[int] = set()
    tri_rows_set: set[int] = set()

    for (t1_id, t0_id), _ in ple_bigram_freq.most_common():
        if len(bi_rows_set) >= target_bi_rows:
            break
        h2 = ((t1_id * m0) & MASK64) ^ ((t0_id * m1) & MASK64)
        for h_idx in range(8):
            bi_rows_set.add(ho[h_idx] + (h2 % hv[h_idx]))

    # If bigram corpus had fewer unique rows than 70% quota, hand remaining capacity to trigram rows!
    rem_tri_cap = max_entries - len(bi_rows_set)
    for (t1_id, t0_id, tm1), _ in ple_trigram_freq.most_common():
        if len(tri_rows_set) >= max(target_tri_rows, rem_tri_cap):
            break
        h3 = ((t1_id * m0) & MASK64) ^ ((t0_id * m1) & MASK64) ^ ((tm1 * m2) & MASK64)
        for h_idx in range(8, 16):
            tri_rows_set.add(ho[h_idx] + (h3 % hv[h_idx]))

    hot_rows = sorted(bi_rows_set | tri_rows_set)[:max_entries]
    hot_path = out_dir / hot_filename
    # Extract 66B rows in ascending LBA order via mmap + fast C FNV-1a (handles 512 MB-1 GB in seconds!)
    data_off = hdr["data_offset"]
    checksum = FNV_OFFSET
    chunk_records = 65536
    rec_stride = 4 + PLE_W4_ROW_STRIDE
    pack_u32 = struct.Struct("<I").pack_into
    with ple_path.open("rb") as pf, hot_path.open("wb") as hf:
        mm = mmap.mmap(pf.fileno(), 0, access=mmap.ACCESS_READ)
        try:
            hf.write(b"\x00" * 64)
            rec_buf = bytearray(chunk_records * rec_stride)
            mv = memoryview(mm)
            n_hot = len(hot_rows)
            for start in range(0, n_hot, chunk_records):
                batch = hot_rows[start : start + chunk_records]
                nb = len(batch)
                out_off = 0
                for grow in batch:
                    pack_u32(rec_buf, out_off, grow)
                    src_off = data_off + grow * PLE_W4_ROW_STRIDE
                    rec_buf[out_off + 4 : out_off + rec_stride] = mv[src_off : src_off + PLE_W4_ROW_STRIDE]
                    out_off += rec_stride
                slice_bytes = memoryview(rec_buf)[:out_off]
                checksum = fnv1a_64_update(checksum, rec_buf if nb == chunk_records else bytearray(slice_bytes))
                hf.write(slice_bytes)
            mv.release()
        finally:
            mm.close()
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
        "trans_table_path": str(trans_path) if not skip_trans else None,
        "trans_table_bytes": trans_path.stat().st_size if (not skip_trans and trans_path.exists()) else 0,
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
    ap.add_argument("--zh-mb", type=int, default=10)
    ap.add_argument("--en-mb", type=int, default=10)
    ap.add_argument("--py-mb", type=int, default=8)
    ap.add_argument("--cpp-mb", type=int, default=6)
    ap.add_argument("--extra-dir", action="append", default=[], help="Extra corpus dir as PATH:MB (repeatable)")
    ap.add_argument("--max-bigrams", type=int, default=250000)
    ap.add_argument("--hot-max-mb", type=int, default=96)
    ap.add_argument("--hot-filename", type=str, default="ple_hot_init_v1.bin")
    ap.add_argument("--skip-trans", action="store_true")
    ap.add_argument("--banned-file", type=Path, default=None)
    args = ap.parse_args()
    extra_dirs: list[tuple[Path, int]] = []
    for item in args.extra_dir:
        if ":" in item:
            p_str, mb_str = item.rsplit(":", 1)
            extra_dirs.append((Path(p_str), int(mb_str)))
        else:
            extra_dirs.append((Path(item), 20))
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
        zh_mb=args.zh_mb,
        en_mb=args.en_mb,
        py_mb=args.py_mb,
        cpp_mb=args.cpp_mb,
        extra_dirs=extra_dirs,
        hot_filename=args.hot_filename,
        skip_trans=args.skip_trans,
    )


if __name__ == "__main__":
    main()
