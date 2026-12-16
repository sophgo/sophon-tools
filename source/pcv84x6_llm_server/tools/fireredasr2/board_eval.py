#!/usr/bin/env python3
"""CV84X6 board-side accuracy, latency/RTF, ION memory, and HTTP E2E evaluator.

Zero runtime dependency on ``torch``, ``torchaudio``, ``kaldiio``,
``kaldi_native_fbank``, or ``sentencepiece``.
"""

from __future__ import annotations

import argparse
import concurrent.futures
import gc
import http.client
import json
import os
import re
import statistics
import subprocess
import sys
import time
import urllib.parse
import uuid
import wave
from pathlib import Path

import numpy as np


# ---------------------------------------------------------------------------
# Text normalization & edit-distance CER / WER
# ---------------------------------------------------------------------------

_PUNCT_RE = re.compile(r"[\s\.,!?;:'\"()\[\]{}<>，。！？；：、（）《》【】“”‘’\-_/\\]+")
_CJK_RE = re.compile(r"[\u4e00-\u9fff]")


def _levenshtein(ref: list[str], hyp: list[str]) -> tuple[int, int, int, int]:
    """Return (edits, subs, dels, ins) between token sequences."""
    n, m = len(ref), len(hyp)
    dp = [[0] * (m + 1) for _ in range(n + 1)]
    for i in range(n + 1):
        dp[i][0] = i
    for j in range(m + 1):
        dp[0][j] = j
    for i in range(1, n + 1):
        ri = ref[i - 1]
        row = dp[i]
        prev = dp[i - 1]
        for j in range(1, m + 1):
            cost = 0 if ri == hyp[j - 1] else 1
            sub = prev[j - 1] + cost
            dl = prev[j] + 1
            ins = row[j - 1] + 1
            row[j] = sub if sub <= dl and sub <= ins else (dl if dl <= ins else ins)
    # Backtrace for sub/del/ins counts
    i, j = n, m
    subs = dels = ins = 0
    while i > 0 or j > 0:
        if i > 0 and j > 0 and ref[i - 1] == hyp[j - 1] and dp[i][j] == dp[i - 1][j - 1]:
            i -= 1
            j -= 1
        elif i > 0 and j > 0 and dp[i][j] == dp[i - 1][j - 1] + 1:
            subs += 1
            i -= 1
            j -= 1
        elif i > 0 and dp[i][j] == dp[i - 1][j] + 1:
            dels += 1
            i -= 1
        else:
            ins += 1
            j -= 1
    return dp[n][m], subs, dels, ins


def _char_tokens(text: str) -> list[str]:
    cleaned = _PUNCT_RE.sub("", text.lower())
    return list(cleaned)


def _word_tokens(text: str) -> list[str]:
    """Split English words by whitespace while keeping CJK chars as individual units."""
    spaced = _CJK_RE.sub(lambda m: f" {m.group(0)} ", text.lower())
    cleaned = re.sub(r"[\.,!?;:'\"()\[\]{}<>，。！？；：、（）《》【】“”‘’\-_/\\]+", " ", spaced)
    return [tok for tok in cleaned.split() if tok]


def compute_cer(ref: str, hyp: str) -> dict:
    r, h = _char_tokens(ref), _char_tokens(hyp)
    edits, subs, dels, ins = _levenshtein(r, h)
    denom = max(1, len(r))
    return {
        "cer": round(edits / denom, 6),
        "edits": edits,
        "ref_len": len(r),
        "hyp_len": len(h),
        "sub": subs,
        "del": dels,
        "ins": ins,
    }


def compute_wer(ref: str, hyp: str) -> dict:
    r, h = _word_tokens(ref), _word_tokens(hyp)
    edits, subs, dels, ins = _levenshtein(r, h)
    denom = max(1, len(r))
    return {
        "wer": round(edits / denom, 6),
        "edits": edits,
        "ref_len": len(r),
        "hyp_len": len(h),
        "sub": subs,
        "del": dels,
        "ins": ins,
    }


# ---------------------------------------------------------------------------
# CV84X6 ION NPU memory probing
# ---------------------------------------------------------------------------

def read_ion_npu_stats(sudo_pw: str | None = None) -> dict:
    """Read CV84X6 NPU ION heap total/used/free bytes."""
    paths = [
        "/sys/kernel/debug/ion/cvi_npu_heap_dump/summary",
        "/sys/kernel/debug/ion/bm_npu_heap_dump/summary",
    ]
    raw = ""
    for p in paths:
        try:
            with open(p, encoding="utf-8", errors="replace") as fh:
                raw = "".join(fh.readline() for _ in range(5))
            if raw.strip():
                break
        except FileNotFoundError:
            continue
        except PermissionError:
            if sudo_pw is not None:
                proc = subprocess.run(
                    ["sudo", "-S", "head", "-n", "5", p],
                    input=f"{sudo_pw}\n",
                    text=True,
                    capture_output=True,
                    timeout=5,
                )
                if proc.returncode == 0 and proc.stdout.strip():
                    raw = proc.stdout
                    break
    info: dict[str, int | str] = {"source": "unknown"}
    if raw:
        info["source"] = "debugfs_ion"
        # Example summary lines:
        #   [0] npu heap size:32212254720 bytes, used:21711708160 bytes
        #   usage rate:68%, memory usage peak 26089742336 bytes
        m_total = re.search(r"heap\s+size\s*[:=]\s*(\d+)", raw, re.I)
        m_used = re.search(r"used\s*[:=]\s*(\d+)", raw, re.I)
        m_peak = re.search(r"peak\s*[:=]?\s*(\d+)", raw, re.I)
        if m_total:
            info["total_bytes"] = int(m_total.group(1))
        if m_used:
            info["used_bytes"] = int(m_used.group(1))
        if m_peak:
            info["peak_bytes"] = int(m_peak.group(1))
        if "total_bytes" in info and "used_bytes" in info:
            info["free_bytes"] = int(info["total_bytes"]) - int(info["used_bytes"])
        info["raw"] = raw.strip()
        return info

    # Fallback: parse /proc/bmsophon or bm-smi
    try:
        proc = subprocess.run(["bm-smi", "--op=0"], text=True, capture_output=True, timeout=5)
        if proc.returncode == 0:
            info["source"] = "bm-smi"
            info["raw"] = proc.stdout.strip()[:1000]
            m = re.search(r"(\d+)\s*MB\s*/\s*(\d+)\s*MB", proc.stdout)
            if m:
                info["used_bytes"] = int(m.group(1)) * 1024 * 1024
                info["total_bytes"] = int(m.group(2)) * 1024 * 1024
                info["free_bytes"] = info["total_bytes"] - info["used_bytes"]
    except Exception as exc:
        info["error"] = str(exc)
    return info


# ---------------------------------------------------------------------------
# Audio helpers & direct C-API evaluation
# ---------------------------------------------------------------------------

def _load_wav_float32(path: Path) -> tuple[np.ndarray, int, float]:
    with wave.open(str(path), "rb") as w:
        sr = w.getframerate()
        n = w.getnframes()
        raw = w.readframes(n)
    arr = np.frombuffer(raw, dtype=np.int16).astype(np.float32) / 32768.0
    return arr, sr, n / float(sr)


def _join_texts(parts: list[str]) -> str:
    out = ""
    for piece in parts:
        piece = piece.strip()
        if not piece:
            continue
        if not out:
            out = piece
            continue
        if out[-1].isascii() and out[-1].isalnum() and piece[0].isascii() and piece[0].isalnum():
            out = f"{out} {piece}"
        else:
            out = f"{out}{piece}"
    return out


def _run_direct_eval(args: argparse.Namespace) -> dict:
    repo_root = Path(args.repo_root).resolve()
    sys.path.insert(0, str(repo_root))

    from app.engine.cores import parse_core_list
    from app.engine.firered_asr2 import FireRedAsr2NativeEngine, resolve_firered_assets
    from app.engine.firered_asr2_fe import (
        KaldiCmvn,
        FireRedDict,
        extract_fbank_cmvn,
        plan_audio_segments,
    )

    ref_data = json.loads(Path(args.ref_json).read_text(encoding="utf-8"))
    audio_root = Path(args.audio_root).resolve()
    model_path = Path(args.model_path).resolve()
    config_dir = Path(args.config_dir).resolve() if args.config_dir else model_path.parent
    cmvn_path, dict_path = resolve_firered_assets(str(model_path), str(config_dir))
    cmvn = KaldiCmvn.from_file(cmvn_path)
    tok_dict = FireRedDict.from_file(dict_path)

    sudo_pw = args.sudo_password or os.environ.get("CV_BOARD_SUDO_PW")
    ion_before = read_ion_npu_stats(sudo_pw)
    print(f"[eval] ION before load: used={ion_before.get('used_bytes')} free={ion_before.get('free_bytes')}", flush=True)

    t_load0 = time.perf_counter()
    engine = FireRedAsr2NativeEngine(
        str(model_path), str(Path(args.lib_path).resolve()), dev_id=args.dev_id,
        core_list=parse_core_list(args.core_list) if args.core_list is not None else None,
    )
    load_ms = (time.perf_counter() - t_load0) * 1000.0
    ion_loaded = read_ion_npu_stats(sudo_pw)
    print(
        f"[eval] Loaded {model_path.name} in {load_ms:.1f} ms | "
        f"buckets={list(zip(engine.bucket_t_in, engine.bucket_t_enc))} "
        f"has_logits={engine.has_logits} ion_mmap={engine.using_ion_mmap} | "
        f"ION delta={(ion_loaded.get('used_bytes', 0) - ion_before.get('used_bytes', 0)) / (1024**2):.1f} MiB",
        flush=True,
    )

    beams = [int(x) for x in args.beams.split(",") if x.strip()]
    max_seg_s = float(args.max_seg_s)
    ion_peak_used = ion_loaded.get("used_bytes", 0)
    per_beam_results: dict[str, dict] = {}

    def infer_wav(engine, wav_path: Path, beam_size: int) -> dict:
        nonlocal ion_peak_used
        waveform, sr, dur = _load_wav_float32(wav_path)
        t_all0 = time.perf_counter()
        plan = plan_audio_segments(waveform, dur, max_segment_s=max_seg_s)
        seg_texts = []
        seg_details = []
        fbank_ms = enc_ms = ckv_ms = dec_ms = nat_ms = 0.0
        total_steps = 0
        for s, e in plan:
            s0 = max(0, min(waveform.size, int(round(s * sr))))
            s1 = max(s0, min(waveform.size, int(round(e * sr))))
            t_fb0 = time.perf_counter()
            feats = extract_fbank_cmvn(waveform[s0:s1], cmvn, scale_int16=True)
            fb = (time.perf_counter() - t_fb0) * 1000.0
            fbank_ms += fb
            if feats.shape[0] == 0:
                seg_texts.append("")
                continue
            tokens, tm = engine.transcribe_features(
                feats,
                sos_id=tok_dict.sos_id,
                eos_id=tok_dict.eos_id,
                max_dec_len=0,
                beam_size=beam_size,
                softmax_smoothing=1.25,
                length_penalty=0.6,
                eos_penalty=1.0,
            )
            txt = tok_dict.detokenize(tokens, lowercase=True)
            seg_texts.append(txt)
            enc_ms += tm.encoder_ms
            ckv_ms += tm.cross_kv_ms
            dec_ms += tm.decoder_ms
            nat_ms += tm.total_ms
            total_steps += tm.decode_steps
            seg_details.append(
                {
                    "start_s": round(s, 3),
                    "end_s": round(e, 3),
                    "bucket_index": tm.bucket_index,
                    "bucket_t_in": tm.bucket_t_in,
                    "bucket_t_enc": tm.bucket_t_enc,
                    "valid_frames": tm.valid_frames,
                    "enc_valid_len": tm.enc_valid_len,
                    "decode_steps": tm.decode_steps,
                    "fbank_ms": round(fb, 2),
                    "encoder_ms": round(tm.encoder_ms, 2),
                    "cross_kv_ms": round(tm.cross_kv_ms, 2),
                    "decoder_ms": round(tm.decoder_ms, 2),
                    "native_total_ms": round(tm.total_ms, 2),
                    "text": txt,
                }
            )
        e2e_ms = (time.perf_counter() - t_all0) * 1000.0
        cur_ion = read_ion_npu_stats(sudo_pw)
        if cur_ion.get("used_bytes", 0) > ion_peak_used:
            ion_peak_used = cur_ion["used_bytes"]
        return {
            "text": _join_texts(seg_texts),
            "duration_s": round(dur, 3),
            "num_segments": len(plan),
            "fbank_ms": round(fbank_ms, 2),
            "encoder_ms": round(enc_ms, 2),
            "cross_kv_ms": round(ckv_ms, 2),
            "decoder_ms": round(dec_ms, 2),
            "native_total_ms": round(nat_ms, 2),
            "e2e_ms": round(e2e_ms, 2),
            "decode_steps": total_steps,
            "tok_per_s": round(total_steps / (dec_ms / 1000.0), 2) if dec_ms > 0 else 0.0,
            "rtf": round((e2e_ms / 1000.0) / dur, 5) if dur > 0 else 0.0,
            "segments": seg_details,
        }

    # Warmup on first clip across every bucket? Warmup on first available short clip.
    if ref_data["items"]:
        first_wav = audio_root / ref_data["items"][0]["rel_path"]
        if first_wav.is_file():
            infer_wav(engine, first_wav, beams[0])

    for beam in beams:
        if beam > 1 and not engine.has_logits:
            print(f"[eval] Skipping beam_size={beam} (model has no logits output)", flush=True)
            continue
        items_out = []
        tot_cer_edits_b1 = tot_cer_ref_b1 = 0
        tot_cer_edits_b3 = tot_cer_ref_b3 = 0
        tot_cer_edits_seg = tot_cer_ref_seg = 0
        tot_wer_edits_en = tot_wer_ref_en = 0
        bench_summary = {}

        for item in ref_data["items"]:
            wav_path = audio_root / item["rel_path"]
            if not wav_path.is_file():
                print(f"[warn] missing wav on board: {wav_path}", file=sys.stderr)
                continue

            repeats = args.bench_repeats if item["category"] == "bench_durations" else 1
            runs = [infer_wav(engine, wav_path, beam) for _ in range(repeats)]
            best = runs[0]
            # Use median timings across repeated runs for benchmark clips
            if repeats > 1:
                med = dict(best)
                for k in ("fbank_ms", "encoder_ms", "cross_kv_ms", "decoder_ms", "native_total_ms", "e2e_ms", "tok_per_s", "rtf"):
                    med[k] = round(statistics.median(r[k] for r in runs), 5 if k == "rtf" else 2)
                med["repeats"] = repeats
                best = med

            ref_b1 = item["ref_beam1"]["text"]
            ref_b3 = item["ref_beam3"]["text"]
            ref_seg = item[f"ref_seg_beam{beam}"]["text"] if f"ref_seg_beam{beam}" in item else ref_b3
            cer_vs_b1 = compute_cer(ref_b1, best["text"])
            cer_vs_b3 = compute_cer(ref_b3, best["text"])
            cer_vs_seg = compute_cer(ref_seg, best["text"])
            wer_vs_b3 = compute_wer(ref_b3, best["text"])
            cer_vs_gt = compute_cer(item["ground_truth"], best["text"]) if item.get("ground_truth") else None

            tot_cer_edits_b1 += cer_vs_b1["edits"]
            tot_cer_ref_b1 += cer_vs_b1["ref_len"]
            tot_cer_edits_b3 += cer_vs_b3["edits"]
            tot_cer_ref_b3 += cer_vs_b3["ref_len"]
            tot_cer_edits_seg += cer_vs_seg["edits"]
            tot_cer_ref_seg += cer_vs_seg["ref_len"]
            if item["category"] in ("english", "zh_en_mixed"):
                tot_wer_edits_en += wer_vs_b3["edits"]
                tot_wer_ref_en += wer_vs_b3["ref_len"]

            rec = {
                "uttid": item["uttid"],
                "category": item["category"],
                "rel_path": item["rel_path"],
                "ground_truth": item.get("ground_truth", ""),
                "ref_beam1": ref_b1,
                "ref_beam3": ref_b3,
                "ref_same_seg_same_beam": ref_seg,
                "hyp": best["text"],
                "cer_vs_ref_beam1": cer_vs_b1,
                "cer_vs_ref_beam3": cer_vs_b3,
                "cer_vs_same_seg_same_beam": cer_vs_seg,
                "wer_vs_ref_beam3": wer_vs_b3,
                "cer_vs_ground_truth": cer_vs_gt,
                "perf": best,
            }
            items_out.append(rec)
            if item["category"] == "bench_durations":
                bench_summary[item["uttid"]] = {
                    "duration_s": best["duration_s"],
                    "num_segments": best["num_segments"],
                    "buckets": [s["bucket_t_enc"] for s in best["segments"]],
                    "fbank_ms": best["fbank_ms"],
                    "encoder_ms": best["encoder_ms"],
                    "cross_kv_ms": best["cross_kv_ms"],
                    "decoder_ms": best["decoder_ms"],
                    "native_total_ms": best["native_total_ms"],
                    "e2e_ms": best["e2e_ms"],
                    "decode_steps": best["decode_steps"],
                    "tok_per_s": best["tok_per_s"],
                    "rtf": best["rtf"],
                    "cer_vs_same_seg": cer_vs_seg["cer"],
                }
            print(
                f"[beam={beam}] {item['uttid']:38s} dur={best['duration_s']:5.2f}s "
                f"enc={best['encoder_ms']:6.1f} ckv={best['cross_kv_ms']:5.1f} "
                f"dec={best['decoder_ms']:6.1f} ({best['decode_steps']:3d}t, {best['tok_per_s']:5.1f}t/s) "
                f"e2e={best['e2e_ms']:6.1f}ms RTF={best['rtf']:.4f} "
                f"CER(seg)={cer_vs_seg['cer']*100:5.2f}% CER(b3)={cer_vs_b3['cer']*100:5.2f}%",
                flush=True,
            )

        per_beam_results[f"beam_{beam}"] = {
            "beam_size": beam,
            "aggregate": {
                "cer_vs_ref_beam1": round(tot_cer_edits_b1 / max(1, tot_cer_ref_b1), 6),
                "cer_vs_ref_beam3": round(tot_cer_edits_b3 / max(1, tot_cer_ref_b3), 6),
                "cer_vs_same_seg_same_beam": round(tot_cer_edits_seg / max(1, tot_cer_ref_seg), 6),
                "wer_en_mixed_vs_ref_beam3": round(tot_wer_edits_en / max(1, tot_wer_ref_en), 6),
                "exact_match_same_seg": sum(1 for r in items_out if r["cer_vs_same_seg_same_beam"]["edits"] == 0),
                "total_items": len(items_out),
            },
            "bench_durations": bench_summary,
            "items": items_out,
        }

    engine.close()
    del engine
    gc.collect()
    time.sleep(0.5)
    ion_after = read_ion_npu_stats(sudo_pw)
    ion_leaked = (
        ion_after.get("used_bytes", -1) - ion_before.get("used_bytes", -1)
        if "used_bytes" in ion_before and "used_bytes" in ion_after
        else None
    )
    print(
        f"[eval] ION after unload: used={ion_after.get('used_bytes')} "
        f"(delta vs baseline={ion_leaked} B)",
        flush=True,
    )

    return {
        "mode": "direct",
        "model_path": str(model_path),
        "model_size_bytes": model_path.stat().st_size,
        "load_ms": round(load_ms, 2),
        "ion": {
            "before_load": ion_before,
            "after_load": ion_loaded,
            "peak_used_bytes": ion_peak_used,
            "model_used_delta_bytes": (
                ion_loaded.get("used_bytes", 0) - ion_before.get("used_bytes", 0)
                if "used_bytes" in ion_before and "used_bytes" in ion_loaded
                else None
            ),
            "peak_delta_bytes": (
                ion_peak_used - ion_before.get("used_bytes", 0)
                if "used_bytes" in ion_before and ion_peak_used
                else None
            ),
            "after_unload": ion_after,
            "unload_leak_bytes": ion_leaked,
            "clean_unload": ion_leaked == 0,
        },
        "results": per_beam_results,
    }


# ---------------------------------------------------------------------------
# HTTP E2E tests against cv84x6-llm-server (:8001)
# ---------------------------------------------------------------------------

def _multipart_request(
    base_url: str,
    endpoint: str,
    fields: dict[str, str],
    file_field: str,
    filename: str,
    file_bytes: bytes,
    extra_headers: dict[str, str] | None = None,
    timeout: float = 120.0,
) -> tuple[int, dict[str, str], bytes, float]:
    parsed = urllib.parse.urlparse(base_url)
    boundary = f"----FireRedEval{uuid.uuid4().hex}"
    body = bytearray()
    for k, v in fields.items():
        body.extend(f"--{boundary}\r\n".encode())
        body.extend(f'Content-Disposition: form-data; name="{k}"\r\n\r\n{v}\r\n'.encode())
    body.extend(f"--{boundary}\r\n".encode())
    body.extend(
        f'Content-Disposition: form-data; name="{file_field}"; filename="{filename}"\r\n'
        f"Content-Type: application/octet-stream\r\n\r\n".encode()
    )
    body.extend(file_bytes)
    body.extend(f"\r\n--{boundary}--\r\n".encode())

    req_headers = {"Content-Type": f"multipart/form-data; boundary={boundary}"}
    if extra_headers:
        req_headers.update(extra_headers)

    t0 = time.perf_counter()
    conn = http.client.HTTPConnection(parsed.hostname, parsed.port or 80, timeout=timeout)
    try:
        conn.request("POST", endpoint, body=bytes(body), headers=req_headers)
        resp = conn.getresponse()
        data = resp.read()
        elapsed_ms = (time.perf_counter() - t0) * 1000.0
        headers = {k.lower(): v for k, v in resp.getheaders()}
        return resp.status, headers, data, elapsed_ms
    finally:
        conn.close()


def _json_request(
    base_url: str,
    method: str,
    endpoint: str,
    payload: dict | None = None,
    extra_headers: dict[str, str] | None = None,
    timeout: float = 120.0,
) -> tuple[int, dict[str, str], dict]:
    parsed = urllib.parse.urlparse(base_url)
    conn = http.client.HTTPConnection(parsed.hostname, parsed.port or 80, timeout=timeout)
    try:
        hdrs = dict(extra_headers or {})
        body = None
        if payload is not None:
            body = json.dumps(payload).encode("utf-8")
            hdrs["Content-Type"] = "application/json"
        conn.request(method, endpoint, body=body, headers=hdrs)
        resp = conn.getresponse()
        raw = resp.read()
        resp_hdrs: dict[str, str] = {}
        cookies: list[str] = []
        for k, v in resp.getheaders():
            kl = k.lower()
            if kl == "set-cookie":
                cookies.append(v.split(";", 1)[0])
            else:
                resp_hdrs[kl] = v
        if cookies:
            resp_hdrs["cookie"] = "; ".join(cookies)
        try:
            obj = json.loads(raw.decode("utf-8")) if raw else {}
        except Exception:
            obj = {"raw": raw.decode("utf-8", "replace")}
        return resp.status, resp_hdrs, obj
    finally:
        conn.close()


def _run_http_eval(args: argparse.Namespace) -> dict:
    base_url = args.base_url.rstrip("/")
    model_id = args.model_id
    audio_root = Path(args.audio_root).resolve()

    out: dict = {"mode": "http", "base_url": base_url, "model_id": model_id, "checks": {}}

    # 0. Admin login -> load model -> create inference Bearer key
    st_login, hdr_login, _ = _json_request(
        base_url, "POST", "/api/login", {"password": args.admin_password}
    )
    cookie = hdr_login.get("cookie", "")
    admin_hdrs = {"Cookie": cookie} if cookie else {}

    t_load0 = time.perf_counter()
    st_load, _, load_resp = _json_request(
        base_url, "POST", f"/api/models/{model_id}/load", {}, extra_headers=admin_hdrs, timeout=180.0
    )
    load_ms = (time.perf_counter() - t_load0) * 1000.0
    st_key, _, key_resp = _json_request(
        base_url, "POST", "/api/keys", {"name": "firered-board-eval"}, extra_headers=admin_hdrs
    )
    bearer_hdrs = {"Authorization": f"Bearer {key_resp.get('key', '')}"} if key_resp.get("key") else {}
    out["checks"]["login_and_load"] = {
        "login_status": st_login,
        "load_status": st_load,
        "load_ms": round(load_ms, 2),
        "key_status": st_key,
        "pass": st_login == 200 and st_load == 200 and st_key == 200 and bool(bearer_hdrs),
    }
    print(f"[http:load] login={st_login} load={st_load} ({load_ms:.0f}ms) key={st_key}", flush=True)

    # 1. /v1/models
    st, _, models_payload = _json_request(base_url, "GET", "/v1/models", extra_headers=bearer_hdrs)
    model_ids = [m.get("id") for m in models_payload.get("data", [])]
    out["checks"]["models_endpoint"] = {
        "status": st,
        "model_ids": model_ids,
        "pass": st == 200 and model_id in model_ids,
    }

    # 2. Format matrix: WAV / MP3 / M4A on /v1/audio/transcriptions
    audio_cases = [
        ("wav_zh", audio_root / "assets" / "hello_zh.wav"),
        ("wav_en", audio_root / "eval_suite" / "en_medium_10s.wav"),
        ("wav_zhen", audio_root / "eval_suite" / "zhen_mixed_10s.wav"),
        ("mp3_zhen", audio_root / "eval_suite" / "zhen_mixed_10s_e2e.mp3"),
        ("m4a_zhen", audio_root / "eval_suite" / "zhen_mixed_10s.m4a"),
    ]
    fmt_results = {}
    for label, path in audio_cases:
        if not path.is_file():
            fmt_results[label] = {"skipped": True, "path": str(path)}
            continue
        status, _, data, ms = _multipart_request(
            base_url,
            "/v1/audio/transcriptions",
            {"model": model_id, "response_format": "verbose_json"},
            "file",
            path.name,
            path.read_bytes(),
            extra_headers=bearer_hdrs,
        )
        parsed = json.loads(data.decode("utf-8")) if status == 200 else {"raw": data.decode("utf-8", "replace")}
        fmt_results[label] = {
            "status": status,
            "latency_ms": round(ms, 2),
            "text": parsed.get("text", ""),
            "duration": parsed.get("duration"),
            "segments": len(parsed.get("segments", [])),
            "pass": status == 200 and bool(parsed.get("text", "").strip()),
        }
        print(f"[http:{label}] status={status} {ms:.1f}ms text='{fmt_results[label]['text'][:50]}'", flush=True)
    out["checks"]["audio_formats"] = fmt_results

    # 3. response_format variants: json, text, srt, vtt
    rf_wav = audio_root / "eval_suite" / "zhen_mixed_10s.wav"
    rf_bytes = rf_wav.read_bytes()
    rf_results = {}
    for rf in ("json", "text", "srt", "vtt"):
        status, _, data, ms = _multipart_request(
            base_url,
            "/v1/audio/transcriptions",
            {"model": model_id, "response_format": rf},
            "file",
            rf_wav.name,
            rf_bytes,
            extra_headers=bearer_hdrs,
        )
        body = data.decode("utf-8", "replace")
        ok = status == 200 and bool(body.strip())
        if rf == "vtt":
            ok = ok and body.startswith("WEBVTT")
        elif rf == "srt":
            ok = ok and "-->" in body
        elif rf == "json":
            ok = ok and bool(json.loads(body).get("text", "").strip())
        rf_results[rf] = {"status": status, "latency_ms": round(ms, 2), "preview": body[:120], "pass": ok}
    out["checks"]["response_formats"] = rf_results

    # 4. Streaming SSE (/api/apps/asr/transcriptions/stream) on >30s long audio + parity vs plain verbose_json
    stream_wav = audio_root / "eval_suite" / "zh_long_30s.wav"
    if not stream_wav.is_file():
        stream_wav = rf_wav
    stream_bytes = stream_wav.read_bytes()
    st_plain, _, plain_data, plain_ms = _multipart_request(
        base_url,
        "/v1/audio/transcriptions",
        {"model": model_id, "response_format": "verbose_json"},
        "file",
        stream_wav.name,
        stream_bytes,
        extra_headers=bearer_hdrs,
    )
    plain_text = json.loads(plain_data.decode("utf-8")).get("text", "") if st_plain == 200 else ""

    status, headers, data, ms = _multipart_request(
        base_url,
        "/api/apps/asr/transcriptions/stream",
        {"model": model_id},
        "file",
        stream_wav.name,
        stream_bytes,
        extra_headers=admin_hdrs,
    )
    sse_text = data.decode("utf-8", "replace")
    frames = []
    for chunk in sse_text.split("\n\n"):
        chunk = chunk.strip()
        if not chunk:
            continue
        for line in chunk.splitlines():
            if line.startswith("data:"):
                raw_d = line[len("data:"):].strip()
                try:
                    frames.append(json.loads(raw_d))
                except Exception:
                    frames.append({"type": "raw", "raw": raw_d})
    ev_types = [f.get("type", "unknown") for f in frames]
    done_ev = next((f for f in reversed(frames) if f.get("type") == "done"), {})
    final_text = done_ev.get("text", "")
    out["checks"]["sse_stream"] = {
        "status": status,
        "content_type": headers.get("content-type", ""),
        "latency_ms": round(ms, 2),
        "plain_latency_ms": round(plain_ms, 2),
        "event_sequence": ev_types,
        "final_text": final_text,
        "matches_plain_verbose_json": final_text == plain_text and bool(final_text.strip()),
        "pass": (
            status == 200
            and headers.get("content-type", "").startswith("text/event-stream")
            and len(ev_types) >= 3
            and ev_types[0] == "meta"
            and "segment" in ev_types
            and ev_types[-1] == "done"
            and final_text == plain_text
            and bool(final_text.strip())
        ),
    }
    print(
        f"[http:sse] status={status} events={ev_types} {ms:.1f}ms "
        f"matches_plain={out['checks']['sse_stream']['matches_plain_verbose_json']}",
        flush=True,
    )

    # 5. Concurrent requests (4 simultaneous clients)
    conc_files = [
        audio_root / "assets" / "hello_zh.wav",
        audio_root / "eval_suite" / "en_short_3s.wav",
        audio_root / "eval_suite" / "zhen_mixed_10s.wav",
        audio_root / "eval_suite" / "cantonese_dialect.wav",
    ]
    conc_files = [p for p in conc_files if p.is_file()]

    def _fire(p: Path) -> dict:
        st_c, _, dt_c, ms_c = _multipart_request(
            base_url,
            "/v1/audio/transcriptions",
            {"model": model_id, "response_format": "json"},
            "file",
            p.name,
            p.read_bytes(),
            extra_headers=bearer_hdrs,
        )
        txt = json.loads(dt_c.decode("utf-8")).get("text", "") if st_c == 200 else dt_c.decode("utf-8", "replace")
        return {"file": p.name, "status": st_c, "latency_ms": round(ms_c, 2), "text": txt, "pass": st_c == 200 and bool(txt.strip())}

    t_c0 = time.perf_counter()
    with concurrent.futures.ThreadPoolExecutor(max_workers=len(conc_files)) as ex:
        conc_res = list(ex.map(_fire, conc_files))
    conc_wall_ms = (time.perf_counter() - t_c0) * 1000.0
    out["checks"]["concurrent"] = {
        "concurrency": len(conc_files),
        "wall_ms": round(conc_wall_ms, 2),
        "requests": conc_res,
        "pass": all(r["pass"] for r in conc_res),
    }
    print(f"[http:concurrent] n={len(conc_files)} wall={conc_wall_ms:.1f}ms all_pass={out['checks']['concurrent']['pass']}", flush=True)

    # 6. Explicit model unload via API
    st_unload, _, _ = _json_request(
        base_url, "POST", f"/api/models/{model_id}/unload", {}, extra_headers=admin_hdrs
    )
    out["checks"]["unload"] = {"status": st_unload, "pass": st_unload == 200}

    out["all_pass"] = (
        out["checks"]["login_and_load"]["pass"]
        and out["checks"]["models_endpoint"]["pass"]
        and all(v.get("pass", True) for v in fmt_results.values())
        and all(v["pass"] for v in rf_results.values())
        and out["checks"]["sse_stream"]["pass"]
        and out["checks"]["concurrent"]["pass"]
        and out["checks"]["unload"]["pass"]
    )
    return out


def main() -> int:
    parser = argparse.ArgumentParser(description="Board-side FireRedASR2-AED evaluator")
    sub = parser.add_subparsers(dest="cmd", required=True)

    p_dir = sub.add_parser("direct", help="Direct native C-API accuracy, RTF & ION eval")
    p_dir.add_argument("--repo-root", required=True)
    p_dir.add_argument("--model-path", required=True)
    p_dir.add_argument("--config-dir", default="")
    p_dir.add_argument("--lib-path", required=True)
    p_dir.add_argument("--ref-json", required=True)
    p_dir.add_argument("--audio-root", required=True)
    p_dir.add_argument("--dev-id", type=int, default=0)
    p_dir.add_argument("--core-list", "--core_list")
    p_dir.add_argument("--beams", default="1,3")
    p_dir.add_argument("--max-seg-s", type=float, default=30.0)
    p_dir.add_argument("--bench-repeats", type=int, default=3)
    p_dir.add_argument("--sudo-password", default=None)
    p_dir.add_argument("--out", required=True)

    p_http = sub.add_parser("http", help="HTTP E2E eval against running cv84x6-llm-server")
    p_http.add_argument("--base-url", default="http://127.0.0.1:8001")
    p_http.add_argument("--model-id", default="fireredasr2-aed")
    p_http.add_argument("--admin-password", default="admin")
    p_http.add_argument("--audio-root", required=True)
    p_http.add_argument("--out", required=True)

    args = parser.parse_args()
    result = _run_direct_eval(args) if args.cmd == "direct" else _run_http_eval(args)
    out_path = Path(args.out).resolve()
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text(json.dumps(result, ensure_ascii=False, indent=2), encoding="utf-8")
    print(f"[eval] Wrote report to {out_path}", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
