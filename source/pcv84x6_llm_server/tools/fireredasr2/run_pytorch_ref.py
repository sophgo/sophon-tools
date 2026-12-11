#!/usr/bin/env python3
"""Generate official PyTorch FireRedASR2-AED reference transcripts & Fbank diff.

Runs official ``FireRedASR2S`` (``FireRedAsr2.from_pretrained("aed", ...)``)
on CPU across a multi-category evaluation suite (Mandarin, English, Zh-En
mixed, dialects, 3s/10s/20s/30s/60s benchmarks, and >30s/60s long audio) under
both ``beam_size=1`` (greedy) and ``beam_size=3`` (official default).

Also compares ``app.engine.firered_asr2_fe.extract_fbank_cmvn`` (pure numpy)
against official ``ASRFeatExtractor`` (``kaldiio`` + ``kaldi_native_fbank``)
on every audio file.
"""

from __future__ import annotations

import argparse
import importlib.machinery
import json
import os
import sys
import tempfile
import time
import types
import wave
from pathlib import Path

import numpy as np


def _install_torchaudio_stub() -> None:
    """Stub ``torchaudio`` when absent (only used by FireRedASR2S forced-align)."""
    if "torchaudio" in sys.modules:
        return
    try:
        import torchaudio  # noqa: F401
        return
    except ModuleNotFoundError:
        stub = types.ModuleType("torchaudio")
        stub.__spec__ = importlib.machinery.ModuleSpec("torchaudio", None)
        sys.modules["torchaudio"] = stub


def _load_wav_float32(path: Path) -> tuple[np.ndarray, int, float]:
    with wave.open(str(path), "rb") as w:
        assert w.getnchannels() == 1, f"expected mono wav: {path}"
        assert w.getsampwidth() == 2, f"expected 16-bit PCM wav: {path}"
        sr = w.getframerate()
        nframes = w.getnframes()
        raw = w.readframes(nframes)
    arr = np.frombuffer(raw, dtype=np.int16).astype(np.float32) / 32768.0
    return arr, sr, nframes / float(sr)


def _save_wav_int16(path: Path, samples_f32: np.ndarray, sr: int = 16000) -> None:
    pcm = np.clip(np.round(samples_f32 * 32768.0), -32768, 32767).astype(np.int16)
    with wave.open(str(path), "wb") as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(sr)
        w.writeframes(pcm.tobytes())


def _default_eval_entries(audio_root: Path, assets_dir: Path) -> list[dict]:
    gt_map: dict[str, str] = {}
    gt_file = audio_root / "vad_wav" / "text"
    if gt_file.is_file():
        for line in gt_file.read_text(encoding="utf-8").splitlines():
            parts = line.strip().split(None, 1)
            if len(parts) == 2:
                gt_map[parts[0]] = "".join(parts[1].split())

    candidates = [
        # Official Mandarin recordings (with ground truth where available)
        ("mandarin_official", audio_root / "vad_wav" / "BAC009S0764W0121.wav", "BAC009S0764W0121"),
        ("mandarin_official", audio_root / "vad_wav" / "IT0011W0001.wav", "IT0011W0001"),
        ("mandarin_official", audio_root / "vad_wav" / "TEST_NET_Y0000000000_-KTKHdZ2fb8_S00000.wav", "TEST_NET_Y0000000000_-KTKHdZ2fb8_S00000"),
        ("mandarin_official", audio_root / "vad_wav" / "TEST_MEETING_T0000000001_S00000.wav", "TEST_MEETING_T0000000001_S00000"),
        ("mandarin_official", audio_root / "vad_wav" / "TEST_NET_Y0000000028_8DRJotb5-KI_S00207.wav", "TEST_NET_Y0000000028_8DRJotb5-KI_S00207"),
        ("mandarin_official", assets_dir / "hello_zh.wav", "hello_zh"),
        ("mandarin_official", audio_root / "vad_wav4aed" / "5.wav", "aed_5"),
        ("mandarin_official", audio_root / "vad_wav4aed" / "7.wav", "aed_7"),
        ("mandarin_official", audio_root / "vad_wav4aed" / "2.wav", "aed_2"),
        ("mandarin_official", audio_root / "vad_wav4aed" / "8.wav", "aed_8"),
        # English
        ("english", assets_dir / "hello_en.wav", "hello_en"),
        ("english", audio_root / "eval_suite" / "en_short_3s.wav", "en_short_3s"),
        ("english", audio_root / "eval_suite" / "en_medium_10s.wav", "en_medium_10s"),
        # Zh-En mixed
        ("zh_en_mixed", audio_root / "eval_suite" / "zhen_mixed_10s.wav", "zhen_mixed_10s"),
        # Dialects (Cantonese, Liaoning)
        ("dialect", audio_root / "eval_suite" / "cantonese_dialect.wav", "cantonese_dialect"),
        ("dialect", audio_root / "eval_suite" / "liaoning_dialect.wav", "liaoning_dialect"),
        # Duration benchmark clips (3s / 10s / 20s / 30s / 60s)
        ("bench_durations", audio_root / "bench_durations" / "bench_03s.wav", "bench_03s"),
        ("bench_durations", audio_root / "bench_durations" / "bench_10s.wav", "bench_10s"),
        ("bench_durations", audio_root / "bench_durations" / "bench_20s.wav", "bench_20s"),
        ("bench_durations", audio_root / "bench_durations" / "bench_30s.wav", "bench_30s"),
        ("bench_durations", audio_root / "bench_durations" / "bench_60s.wav", "bench_60s"),
        # Long audio (>30s / >60s segmented)
        ("long_audio", audio_root / "eval_suite" / "zh_long_30s.wav", "zh_long_30s"),
        ("long_audio", audio_root / "vad_wav4aed" / "10.wav", "aed_10_70s"),
        ("long_audio", audio_root / "eval_suite" / "zh_long_60s.wav", "zh_long_60s"),
    ]
    entries = []
    for cat, path, uttid in candidates:
        if not path.is_file():
            print(f"[warn] missing audio file, skipping: {path}", file=sys.stderr)
            continue
        rel_audio = (
            os.path.relpath(path, audio_root)
            if str(path).startswith(str(audio_root))
            else f"assets/{path.name}"
        )
        entries.append(
            {
                "uttid": uttid,
                "category": cat,
                "path": str(path),
                "rel_path": rel_audio,
                "ground_truth": gt_map.get(uttid, ""),
            }
        )
    return entries


def _run_aed_single(asr, uttid: str, wav_path: str, beam_size: int) -> dict:
    asr.config.beam_size = beam_size
    t0 = time.perf_counter()
    res = asr.transcribe([uttid], [wav_path])
    elapsed_ms = (time.perf_counter() - t0) * 1000.0
    item = res[0] if res else {"text": "", "confidence": 0.0}
    return {
        "text": item.get("text", ""),
        "confidence": float(item.get("confidence", 0.0)),
        "cpu_ms": round(elapsed_ms, 2),
    }


def _join_texts(parts: list[str]) -> str:
    """Match ``app/engine/aux_backend.py`` ``_join_transcript`` behavior."""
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


def main() -> int:
    parser = argparse.ArgumentParser(description="Run official PyTorch FireRedASR2-AED reference")
    parser.add_argument(
        "--model-dir",
        default="/mnt/sda2/cv84x6_work/fireredasr2_perf/weights/FireRedASR2-AED",
        help="Directory containing model.pth.tar, cmvn.ark, dict.txt, train_bpe1000.model",
    )
    parser.add_argument(
        "--firered-repo",
        default="/mnt/sda2/cv84x6_work/fireredasr2_perf/FireRedASR2S",
        help="Path to FireRedASR2S checkout",
    )
    parser.add_argument(
        "--audio-root",
        default="/mnt/sda2/cv84x6_work/fireredasr2_perf/test_audio",
        help="Root directory of evaluation audio",
    )
    parser.add_argument(
        "--assets-dir",
        default="/mnt/sda2/cv84x6_work/fireredasr2_perf/FireRedASR2S/assets",
        help="Directory of official FireRedASR2S asset wavs",
    )
    parser.add_argument(
        "--max-seg-s",
        type=float,
        default=30.0,
        help="Max segment duration matching CV84X6 bucketed runtime",
    )
    parser.add_argument(
        "--threads",
        type=int,
        default=min(8, os.cpu_count() or 4),
        help="PyTorch CPU threads",
    )
    parser.add_argument(
        "--out",
        default="/mnt/sda2/cv84x6_work/fireredasr2_perf/pytorch_ref.json",
        help="Output JSON path",
    )
    args = parser.parse_args()

    _install_torchaudio_stub()
    repo_root = Path(__file__).resolve().parents[2]
    sys.path.insert(0, str(repo_root))
    sys.path.insert(0, str(Path(args.firered_repo).resolve()))

    import torch
    from app.engine.firered_asr2_fe import (
        KaldiCmvn,
        extract_fbank_cmvn,
        plan_audio_segments,
    )
    from fireredasr2s.fireredasr2.asr import FireRedAsr2, FireRedAsr2Config

    torch.set_num_threads(max(1, args.threads))

    model_dir = Path(args.model_dir).resolve()
    audio_root = Path(args.audio_root).resolve()
    assets_dir = Path(args.assets_dir).resolve()
    out_path = Path(args.out).resolve()
    out_path.parent.mkdir(parents=True, exist_ok=True)

    # Inspect model args first
    ckpt = torch.load(model_dir / "model.pth.tar", map_location="cpu", weights_only=False)
    ckpt_args = vars(ckpt["args"]) if hasattr(ckpt["args"], "__dict__") else dict(ckpt["args"])
    del ckpt

    print(f"[ref] Loading FireRedASR2-AED from {model_dir} (threads={args.threads})...", flush=True)
    t_load = time.perf_counter()
    cfg = FireRedAsr2Config(
        use_gpu=False,
        use_half=False,
        beam_size=3,
        nbest=1,
        decode_max_len=0,
        softmax_smoothing=1.25,
        aed_length_penalty=0.6,
        eos_penalty=1.0,
        return_timestamp=False,
    )
    asr = FireRedAsr2.from_pretrained("aed", str(model_dir), cfg)
    cmvn_np = KaldiCmvn.from_file(model_dir / "cmvn.ark")
    print(f"[ref] Loaded in {time.perf_counter() - t_load:.2f}s", flush=True)

    entries = _default_eval_entries(audio_root, assets_dir)
    results = []

    with tempfile.TemporaryDirectory(prefix="firered_ref_seg_") as tmpdir:
        tmp_path = Path(tmpdir)
        for idx, entry in enumerate(entries, 1):
            wav_path = Path(entry["path"])
            uttid = entry["uttid"]
            waveform, sr, dur = _load_wav_float32(wav_path)
            assert sr == 16000, f"expected 16kHz wav, got {sr}: {wav_path}"

            # 1. Fbank + CMVN parity check vs official ASRFeatExtractor
            off_feats, off_lens, _, _, _ = asr.feat_extractor([str(wav_path)], [uttid])
            off_arr = off_feats[0, : int(off_lens[0])].cpu().numpy()
            np_arr = extract_fbank_cmvn(waveform, cmvn_np, scale_int16=True)
            assert off_arr.shape == np_arr.shape, (
                f"fbank shape mismatch on {uttid}: official={off_arr.shape} vs numpy={np_arr.shape}"
            )
            diff = np.abs(off_arr - np_arr)
            fbank_diff = {
                "frames": int(np_arr.shape[0]),
                "max_abs": float(diff.max()),
                "mean_abs": float(diff.mean()),
                "p99_abs": float(np.percentile(diff, 99)),
            }

            # 2. Plan segments using the exact same silence-valley segmenter as CV84X6 runtime
            plan = plan_audio_segments(waveform, dur, max_segment_s=args.max_seg_s)
            record = {
                "uttid": uttid,
                "category": entry["category"],
                "rel_path": entry["rel_path"],
                "duration_s": round(dur, 3),
                "ground_truth": entry["ground_truth"],
                "segments": [[round(s, 3), round(e, 3)] for s, e in plan],
                "fbank_diff": fbank_diff,
            }

            if len(plan) == 1:
                b1 = _run_aed_single(asr, uttid, str(wav_path), beam_size=1)
                b3 = _run_aed_single(asr, uttid, str(wav_path), beam_size=3)
                record["ref_beam1"] = b1
                record["ref_beam3"] = b3
                record["ref_seg_beam1"] = b1
                record["ref_seg_beam3"] = b3
            else:
                # Segmented reference on the exact same 30s silence-valley chunks
                seg_b1_texts, seg_b3_texts = [], []
                seg_b1_ms, seg_b3_ms = 0.0, 0.0
                for si, (s, e) in enumerate(plan):
                    s0 = max(0, min(waveform.size, int(round(s * sr))))
                    s1 = max(s0, min(waveform.size, int(round(e * sr))))
                    seg_wav = tmp_path / f"{uttid}_seg{si}.wav"
                    _save_wav_int16(seg_wav, waveform[s0:s1], sr)
                    r1 = _run_aed_single(asr, f"{uttid}_s{si}", str(seg_wav), beam_size=1)
                    r3 = _run_aed_single(asr, f"{uttid}_s{si}", str(seg_wav), beam_size=3)
                    seg_b1_texts.append(r1["text"])
                    seg_b3_texts.append(r3["text"])
                    seg_b1_ms += r1["cpu_ms"]
                    seg_b3_ms += r3["cpu_ms"]
                record["ref_seg_beam1"] = {
                    "text": _join_texts(seg_b1_texts),
                    "segment_texts": seg_b1_texts,
                    "cpu_ms": round(seg_b1_ms, 2),
                }
                record["ref_seg_beam3"] = {
                    "text": _join_texts(seg_b3_texts),
                    "segment_texts": seg_b3_texts,
                    "cpu_ms": round(seg_b3_ms, 2),
                }
                # For 30s < dur <= 59s, also run unsegmented official PyTorch full-utterance ref
                if dur <= 59.5:
                    record["ref_beam1"] = _run_aed_single(asr, uttid, str(wav_path), beam_size=1)
                    record["ref_beam3"] = _run_aed_single(asr, uttid, str(wav_path), beam_size=3)
                else:
                    record["ref_beam1"] = record["ref_seg_beam1"]
                    record["ref_beam3"] = record["ref_seg_beam3"]

            results.append(record)
            print(
                f"[{idx:02d}/{len(entries):02d}] {uttid:42s} dur={dur:5.2f}s segs={len(plan)} "
                f"fbank_max={fbank_diff['max_abs']:.2e} "
                f"b1='{record['ref_seg_beam1']['text'][:40]}' "
                f"b3='{record['ref_seg_beam3']['text'][:40]}'",
                flush=True,
            )

    payload = {
        "model_dir": str(model_dir),
        "model_args": {k: (v if isinstance(v, (int, float, str, bool, type(None))) else str(v)) for k, v in ckpt_args.items()},
        "max_seg_s": args.max_seg_s,
        "count": len(results),
        "fbank_max_abs_overall": max((r["fbank_diff"]["max_abs"] for r in results), default=0.0),
        "items": results,
    }
    out_path.write_text(json.dumps(payload, ensure_ascii=False, indent=2), encoding="utf-8")
    print(f"[ref] Wrote {len(results)} reference entries to {out_path}", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
