"""Host unit tests for FireRedASR2-AED frontend, backend, discovery, and API integration."""

from __future__ import annotations

import asyncio
import io
import math
import struct
import wave
from pathlib import Path

import numpy as np
import pytest

from app.core.models import ModelManager, discover_models, is_firered_asr2, kind_of_bmodel
from app.engine import aux_backend
from app.engine.asr_audio import SAMPLE_RATE, UnsupportedAudio, decode_audio
from app.engine.aux_backend import AuxBusy, AuxRequestError
from app.engine.firered_asr2 import FireRedAsr2Backend, FireRedTimings, resolve_firered_assets
from app.engine.firered_asr2_fe import (
    FireRedDict,
    KaldiCmvn,
    extract_fbank_cmvn,
    kaldi_fbank,
    kaldi_mel_filterbank,
    plan_audio_segments,
)


def _make_wav(samples_f32: np.ndarray, rate: int = SAMPLE_RATE) -> bytes:
    pcm = np.clip(np.round(samples_f32 * 32767.0), -32768, 32767).astype("<i2")
    buf = io.BytesIO()
    with wave.open(buf, "wb") as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(rate)
        w.writeframes(pcm.tobytes())
    return buf.getvalue()


def _sine_wav(seconds: float, freq: float = 440.0, amp: float = 0.3) -> bytes:
    n = int(round(seconds * SAMPLE_RATE))
    t = np.arange(n, dtype=np.float32) / float(SAMPLE_RATE)
    return _make_wav(amp * np.sin(2.0 * math.pi * freq * t))


def _write_kaldi_cmvn(path: Path, means: np.ndarray, stds: np.ndarray,
                      count: float = 1000.0, binary: bool = True,
                      float32: bool = False) -> None:
    dim = len(means)
    sum_x = means * count
    sum_x2 = (stds * stds + means * means) * count
    mat = np.zeros((2, dim + 1), dtype=np.float32 if float32 else np.float64)
    mat[0, :dim] = sum_x
    mat[0, dim] = count
    mat[1, :dim] = sum_x2
    if binary:
        tag = b"FM " if float32 else b"DM "
        header = b"\x00B" + tag + b"\x04" + struct.pack("<i", 2) + b"\x04" + struct.pack("<i", dim + 1)
        path.write_bytes(header + mat.tobytes())
    else:
        rows = [" ".join(f"{v:.8f}" for v in mat[r]) for r in range(2)]
        path.write_text("[\n  " + rows[0] + "\n  " + rows[1] + " ]\n", encoding="utf-8")


def _write_sample_dict(path: Path) -> None:
    lines = [
        "<blank> 0",
        "<unk> 1",
        "<pad> 2",
        "<sos> 3",
        "<eos> 4",
        "你 5",
        "好 6",
        "世 7",
        "界 8",
        "▁HELLO 9",
        "▁WORLD 10",
        "<sil> 11",
    ]
    path.write_text("\n".join(lines) + "\n", encoding="utf-8")


# ---------------------------------------------------------------------------
# CMVN + Kaldi Fbank + Dict
# ---------------------------------------------------------------------------

@pytest.mark.parametrize("binary,float32", [(True, False), (True, True), (False, False)])
def test_kaldi_cmvn_parsers_and_apply(tmp_path: Path, binary: bool, float32: bool):
    rng = np.random.default_rng(42)
    means = rng.uniform(5.0, 15.0, size=80)
    stds = rng.uniform(1.0, 4.0, size=80)
    p = tmp_path / "cmvn.ark"
    _write_kaldi_cmvn(p, means, stds, count=5000.0, binary=binary, float32=float32)

    cmvn = KaldiCmvn.from_file(p)
    assert cmvn.dim == 80
    tol = 1e-4 if float32 else 1e-7
    np.testing.assert_allclose(cmvn.means, means, atol=tol)
    np.testing.assert_allclose(cmvn.inv_std, 1.0 / stds, atol=tol)

    x = rng.normal(loc=means, scale=stds, size=(12, 80)).astype(np.float32)
    y = cmvn.apply(x)
    assert y.dtype == np.float32 and y.shape == (12, 80)
    np.testing.assert_allclose(y, (x - means) / stds, atol=1e-4)


def test_kaldi_fbank_geometry_and_scaling():
    bank = kaldi_mel_filterbank()
    assert bank.shape == (257, 80)
    assert bank.dtype == np.float32
    assert float(bank.min()) == 0.0
    assert float(bank.max()) <= 1.0001

    # Too short (< 400 samples) yields 0 frames
    empty = kaldi_fbank(np.zeros(399, dtype=np.float32))
    assert empty.shape == (0, 80)

    # 1.0 s -> 1 + (16000 - 400) // 160 = 98 frames
    wav, dur = decode_audio(_sine_wav(1.0), "a.wav")
    assert dur == pytest.approx(1.0, abs=1e-3)
    fb = kaldi_fbank(wav, scale_int16=True)
    assert fb.shape == (98, 80)
    assert np.all(np.isfinite(fb))

    # Passing already int16-scaled waveform with scale_int16=False matches identically
    fb2 = kaldi_fbank(wav * 32768.0, scale_int16=False)
    np.testing.assert_array_equal(fb, fb2)


def test_firered_dict_detokenize(tmp_path: Path):
    p = tmp_path / "dict.txt"
    _write_sample_dict(p)
    d = FireRedDict.from_file(p)
    assert d.vocab_size == 12
    assert d.sos_id == 3 and d.eos_id == 4 and d.pad_id == 2
    assert d.detokenize([3, 5, 6, 9, 10, 0, 11, 4]) == "你好 hello world"
    assert d.detokenize([5, 6, 9], lowercase=False) == "你好 HELLO"


# ---------------------------------------------------------------------------
# Silence-aware long audio segmentation
# ---------------------------------------------------------------------------

def test_plan_audio_segments_short_is_uncut():
    wav = np.zeros(int(12.5 * SAMPLE_RATE), dtype=np.float32)
    assert plan_audio_segments(wav, 12.5, max_segment_s=30.0) == [(0.0, 12.5)]


def test_plan_audio_segments_cuts_at_silence_valley():
    # 65 s speech with deliberate 1.2 s silence valleys at 26.5 s and 53.5 s
    n = 65 * SAMPLE_RATE
    t = np.arange(n, dtype=np.float32) / float(SAMPLE_RATE)
    wav = 0.25 * np.sin(2.0 * math.pi * 300.0 * t)
    wav[int(26.0 * SAMPLE_RATE):int(27.2 * SAMPLE_RATE)] = 0.0
    wav[int(53.0 * SAMPLE_RATE):int(54.2 * SAMPLE_RATE)] = 0.0

    segs = plan_audio_segments(wav, 65.0, max_segment_s=30.0, min_segment_s=10.0, search_window_s=6.0)
    assert len(segs) == 3
    assert segs[0][0] == 0.0
    assert 25.8 <= segs[0][1] <= 27.4, f"expected cut near 26.5 s valley, got {segs}"
    assert segs[1][0] == segs[0][1]
    assert 52.8 <= segs[1][1] <= 54.4, f"expected cut near 53.5 s valley, got {segs}"
    assert segs[2][0] == segs[1][1]
    assert segs[-1][1] == pytest.approx(65.0)
    assert all(e - s <= 30.0 + 1e-6 for s, e in segs)


# ---------------------------------------------------------------------------
# Model discovery & coexistence with Qwen3-ASR
# ---------------------------------------------------------------------------

def test_model_discovery_and_coexistence(tmp_path: Path):
    assert kind_of_bmodel("fireredasr2-aed_w8bf16_cv84x6_4core_static.bmodel") == "asr"
    assert kind_of_bmodel("firered-asr2-aed_bf16.bmodel") == "asr"
    assert kind_of_bmodel("firered_asr2_aed.bmodel") == "asr"
    assert is_firered_asr2("fireredasr2-aed_w8bf16.bmodel")
    assert not is_firered_asr2("qwen3-asr-1.7b_bf16.bmodel")

    models = tmp_path / "models"
    # 1. FireRedASR2 with root-level cmvn.ark + dict.txt
    fr = models / "fireredasr2-aed"
    fr.mkdir(parents=True)
    (fr / "fireredasr2-aed_w8bf16_4core_static.bmodel").write_bytes(b"\x00" * 64)
    _write_kaldi_cmvn(fr / "cmvn.ark", np.zeros(80), np.ones(80))
    _write_sample_dict(fr / "dict.txt")

    # 2. FireRedASR2 missing dict.txt -> has_config must stay False
    fr_bad = models / "fireredasr2-incomplete"
    fr_bad.mkdir(parents=True)
    (fr_bad / "fireredasr2-aed_w8bf16.bmodel").write_bytes(b"\x00" * 64)

    # 3. Coexisting Qwen3-ASR
    qw = models / "qwen3-asr-0.6b"
    (qw / "config").mkdir(parents=True)
    (qw / "qwen3-asr-0.6b_bf16_seq1024_4core_static.bmodel").write_bytes(b"\x00" * 64)
    (qw / "config" / "tokenizer.json").write_text("{}")

    found = {m.model_id: m for m in discover_models(models)}
    assert found["fireredasr2-aed"].kind == "asr"
    assert found["fireredasr2-aed"].has_config is True
    assert found["fireredasr2-incomplete"].kind == "asr"
    assert found["fireredasr2-incomplete"].has_config is False
    assert found["qwen3-asr-0.6b"].kind == "asr"
    assert found["qwen3-asr-0.6b"].has_config is True

    mgr = ModelManager(models, backend_kind="mock", log_dir=tmp_path / "logs")
    mgr.refresh()
    assert mgr.config_dir_for(mgr.get("fireredasr2-aed")) == fr
    assert mgr.get("fireredasr2-incomplete").has_config is False
    assert mgr.config_dir_for(mgr.get("qwen3-asr-0.6b")) == qw / "config"


# ---------------------------------------------------------------------------
# FireRedAsr2Backend with scripted native engine
# ---------------------------------------------------------------------------

class _ScriptedFireRedEngine:
    def __init__(self, responses: list[list[int]]) -> None:
        self._responses = list(responses)
        self._idx = 0
        self.d_model = 1280
        self.max_dec_len = 384
        self.max_frames = 3069
        self.feat_dim = 80
        self.calls: list[tuple[tuple[int, ...], int]] = []
        self.closed = False

    def transcribe_features(self, feats: np.ndarray, *, beam_size: int = 1, **kwargs):
        del kwargs
        self.calls.append((feats.shape, beam_size))
        toks = self._responses[min(self._idx, len(self._responses) - 1)]
        self._idx += 1
        t_enc = max(1, (feats.shape[0] + 3) // 4)
        tm = FireRedTimings(
            bucket_index=0,
            bucket_t_in=515,
            bucket_t_enc=128,
            valid_frames=int(feats.shape[0]),
            enc_valid_len=t_enc,
            decode_steps=len(toks) + 1,
            encoder_ms=12.0,
            cross_kv_ms=2.0,
            decoder_ms=15.0,
            total_ms=29.0,
        )
        return list(toks), tm

    def close(self) -> None:
        self.closed = True


def _make_scripted_backend(tmp_path: Path, responses: list[list[int]],
                           max_seg_s: int = 30, max_queue: int = 4) -> FireRedAsr2Backend:
    cmvn_p = tmp_path / "cmvn.ark"
    dict_p = tmp_path / "dict.txt"
    _write_kaldi_cmvn(cmvn_p, np.zeros(80), np.ones(80))
    _write_sample_dict(dict_p)
    b = FireRedAsr2Backend.__new__(FireRedAsr2Backend)
    b._model_id = "fireredasr2-aed"
    b._config_dir = str(tmp_path)
    b._cmvn = KaldiCmvn.from_file(cmvn_p)
    b._dict = FireRedDict.from_file(dict_p)
    b._engine = _ScriptedFireRedEngine(responses)
    b._gate = aux_backend._Serialised(max_queue)
    b.hidden = b._engine.d_model
    b.seq_len = b._engine.max_dec_len
    b._max_segment_seconds = max_seg_s
    b._beam_size = 1
    b._softmax_smoothing = 1.25
    b._length_penalty = 0.6
    b._eos_penalty = 1.0
    b.last_segment_timings = []
    return b


@pytest.mark.asyncio
async def test_backend_transcribe_and_stream_match_exactly(tmp_path: Path):
    audio = _sine_wav(45.0)
    b_plain = _make_scripted_backend(tmp_path, [[5, 6], [9, 10]], max_seg_s=30)
    b_stream = _make_scripted_backend(tmp_path, [[5, 6], [9, 10]], max_seg_s=30)

    res = await b_plain.transcribe(audio, filename="long.wav", language="zh")
    assert res.text == "你好 hello world"
    assert res.language == "Chinese"
    assert res.segmented is True
    assert len(res.segments) == 2
    assert res.prompt_tokens > 0 and res.completion_tokens == 4

    frames = [f async for f in b_stream.iter_transcribe(audio, filename="long.wav", language="zh")]
    assert [f["type"] for f in frames] == ["meta", "segment", "segment", "done"]
    assert frames[0]["segments_total"] == 2
    assert frames[-1]["text"] == res.text
    assert frames[-1]["language"] == res.language
    for seg_f, seg_r in zip(frames[1:-1], res.segments):
        assert seg_f["text"] == seg_r.text
        assert seg_f["start"] == pytest.approx(seg_r.start)
        assert seg_f["end"] == pytest.approx(seg_r.end)


@pytest.mark.asyncio
async def test_backend_validation_and_queue_refusal(tmp_path: Path):
    b = _make_scripted_backend(tmp_path, [[5, 6]], max_queue=0)
    with pytest.raises(AuxBusy):
        await b.transcribe(_sine_wav(1.0), filename="a.wav")

    b2 = _make_scripted_backend(tmp_path, [[5, 6]], max_queue=2)
    with pytest.raises(AuxRequestError, match="太短"):
        await b2.transcribe(_sine_wav(0.05), filename="tiny.wav")
    with pytest.raises(ValueError, match="不支持的语言"):
        await b2.transcribe(_sine_wav(1.0), filename="a.wav", language="klingon")
    with pytest.raises(UnsupportedAudio):
        await b2.transcribe(b"", filename="empty.wav")


def test_resolve_firered_assets(tmp_path: Path):
    sub = tmp_path / "model"
    cfg = sub / "config"
    cfg.mkdir(parents=True)
    bmodel = sub / "fireredasr2-aed.bmodel"
    bmodel.write_bytes(b"")
    _write_kaldi_cmvn(cfg / "cmvn.ark", np.zeros(80), np.ones(80))
    _write_sample_dict(cfg / "dict.txt")
    c, d = resolve_firered_assets(str(bmodel), str(cfg))
    assert c == cfg / "cmvn.ark" and d == cfg / "dict.txt"

    with pytest.raises(FileNotFoundError, match="cmvn.ark"):
        resolve_firered_assets(str(tmp_path / "missing.bmodel"), str(tmp_path / "none"))


def test_worker_dispatches_firered_vs_qwen3(tmp_path: Path, monkeypatch):
    from app.engine import worker

    seen = []

    class _FakeFireRed:
        def __init__(self, *args, **kwargs):
            seen.append(("firered", args, kwargs))

    class _FakeQwen:
        def __init__(self, *args, **kwargs):
            seen.append(("qwen3", args, kwargs))

    monkeypatch.setattr("app.engine.firered_asr2.FireRedAsr2Backend", _FakeFireRed)
    monkeypatch.setattr("app.engine.aux_backend.AsrBackend", _FakeQwen)

    worker._build_aux_backend("native", "asr", "fireredasr2-aed",
                              "/m/fireredasr2-aed_w8bf16.bmodel", "/m", 0, None, 4, 384)
    worker._build_aux_backend("native", "asr", "qwen3-asr-0.6b",
                              "/m/qwen3-asr-0.6b_bf16.bmodel", "/m/config", 0, None, 4, 512)
    assert [s[0] for s in seen] == ["firered", "qwen3"]


def test_http_transcriptions_with_firered_model_dir(tmp_path: Path):
    """FireRedASR2 model directory is discovered, loaded, and served on /v1/audio/transcriptions."""
    from fastapi.testclient import TestClient

    from app.main import create_app

    models = tmp_path / "models"
    fr = models / "fireredasr2-aed"
    fr.mkdir(parents=True)
    (fr / "fireredasr2-aed_w8bf16_4core_static.bmodel").write_bytes(b"\x00" * 4096)
    _write_kaldi_cmvn(fr / "cmvn.ark", np.zeros(80), np.ones(80))
    _write_sample_dict(fr / "dict.txt")

    app = create_app(
        data_dir=tmp_path / "data",
        models_dir=models,
        backend_kind="mock",
        web_dir=tmp_path / "web",
        context_length_override=4096,
    )
    with TestClient(app) as client:
        assert client.post("/api/login", json={"password": "admin"}).status_code == 200
        mlist = {m["id"]: m for m in client.get("/api/models").json()["models"]}
        assert mlist["fireredasr2-aed"]["kind"] == "asr"
        assert mlist["fireredasr2-aed"]["has_config"] is True
        assert client.post("/api/models/fireredasr2-aed/load").status_code == 200
        key = client.post("/api/keys", json={"name": "fr-test"}).json()["key"]
        r = client.post(
            "/v1/audio/transcriptions",
            headers={"Authorization": f"Bearer {key}"},
            data={"model": "fireredasr2-aed", "response_format": "verbose_json"},
            files={"file": ("hello.wav", _sine_wav(2.0), "audio/wav")},
        )
        assert r.status_code == 200, r.text
        body = r.json()
        assert body["task"] == "transcribe"
        assert body["duration"] == pytest.approx(2.0, abs=0.05)
        assert body["text"]


def test_firered_asr2_catalog_entry_and_required_files(tmp_path: Path):
    """FireRedASR2-AED DFSS catalog entry exposes all 5 pinned artifacts and required files."""
    from app.core.downloader import (
        FIRERED_ASR2_ARTIFACTS,
        FIRERED_ASR2_ID,
        FIRERED_ASR2_PREFIX,
        REQUIRED_FILES,
        catalog_entry,
        catalog_file_set,
        install_incomplete,
    )

    entry = catalog_entry(FIRERED_ASR2_ID)
    assert entry is not None
    assert entry["kind"] == "asr"
    assert entry["verified"] is True
    assert entry["vision"] is False
    assert entry["context"] == 3069
    assert FIRERED_ASR2_PREFIX == "open@sophgo.com:/tools/cv84x6_llm_server/fireredasr2-aed/"
    assert FIRERED_ASR2_ARTIFACTS[0] == (
        "fireredasr2-aed_bf16enc_w8bf16dec_buckets5-30s_bm1684x2_4core_static.bmodel",
        2_005_950_464,
        "0a051d9b7ae956942304ed6b0f100109",
    )
    assert len(entry["files"]) == 5
    file_set = catalog_file_set(entry)
    assert [f["install_as"] for f in file_set] == [p for p, _, _ in FIRERED_ASR2_ARTIFACTS]
    assert entry["required_files"] == list(REQUIRED_FILES[FIRERED_ASR2_ID])

    model_dir = tmp_path / FIRERED_ASR2_ID
    model_dir.mkdir()
    assert install_incomplete(FIRERED_ASR2_ID, model_dir) == ["cmvn.ark", "dict.txt"]
    (model_dir / "cmvn.ark").write_bytes(b"cmvn")
    assert install_incomplete(FIRERED_ASR2_ID, model_dir) == ["dict.txt"]
    (model_dir / "dict.txt").write_text("a\n", encoding="utf-8")
    assert install_incomplete(FIRERED_ASR2_ID, model_dir) == []
