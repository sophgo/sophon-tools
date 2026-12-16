"""Unit tests for MYS-3536 auxiliary model runtime optimizations."""
from __future__ import annotations

import math
import numpy as np
import pytest

from app.engine import asr_audio, ocr_ppocr, ocr_v4
from tools.valen import valen_heads


class TestValenGeluF32:
    def test_preserves_float32_and_matches_exact_erf(self):
        rng = np.random.default_rng(42)
        x = rng.normal(0.0, 2.0, size=(32, 64)).astype(np.float32)
        y = valen_heads._gelu_f32(x)
        assert y.dtype == np.float32, f"expected float32, got {y.dtype}"
        ref = np.array(
            [0.5 * float(v) * (1.0 + math.erf(float(v) / math.sqrt(2.0))) for v in x.ravel()],
            dtype=np.float32,
        ).reshape(x.shape)
        np.testing.assert_allclose(y, ref, rtol=1e-6, atol=1e-6)

    def test_handles_empty_and_extremes(self):
        empty = np.zeros((0, 4), dtype=np.float32)
        assert valen_heads._gelu_f32(empty).dtype == np.float32
        assert valen_heads._gelu_f32(empty).shape == (0, 4)

        ext = np.array([-20.0, -5.0, 0.0, 5.0, 20.0], dtype=np.float32)
        y = valen_heads._gelu_f32(ext)
        assert y.dtype == np.float32
        assert np.all(np.isfinite(y))
        assert y[0] == pytest.approx(0.0, abs=1e-6)
        assert y[2] == pytest.approx(0.0, abs=1e-6)
        assert y[4] == pytest.approx(20.0, abs=1e-5)


class TestPpocrRecBatching:
    def test_default_width_none_preserves_legacy_schedule(self):
        assert list(ocr_ppocr.rec_batches(20)) == [(16, 16), (4, 4)]
        assert list(ocr_ppocr.rec_batches(10)) == [(8, 8), (4, 2)]
        assert list(ocr_ppocr.rec_batches(7)) == [(8, 7)]

    def test_width_1600_caps_batch_at_4(self):
        # Avoids the measured CV84X6 width=1600 b=8/b=16 throughput cliff.
        assert list(ocr_ppocr.rec_batches(16, width=1600)) == [(4, 4)] * 4
        assert list(ocr_ppocr.rec_batches(9, width=1600)) == [(4, 4), (4, 4), (1, 1)]
        assert list(ocr_ppocr.rec_batches(7, width=1600)) == [(4, 4), (4, 3)]
        assert list(ocr_ppocr.rec_batches(3, width=1600)) == [(4, 3)]

    def test_narrow_widths_still_use_large_batches(self):
        assert list(ocr_ppocr.rec_batches(16, width=320)) == [(16, 16)]
        assert list(ocr_ppocr.rec_batches(16, width=800)) == [(16, 16)]


class TestAsrLogMelBlas:
    def test_matches_reference_einsum_bit_accurately(self):
        sr = 16000
        t = np.arange(sr * 2, dtype=np.float32) / sr
        wave = (0.3 * np.sin(2.0 * np.pi * 440.0 * t) + 0.1 * np.cos(2.0 * np.pi * 1200.0 * t)).astype(np.float32)
        got = asr_audio.log_mel(wave)
        assert got.shape[0] == 128
        assert np.all(np.isfinite(got))

        # Independent reference using explicit float64 einsum on the exact same padded STFT
        keep = wave.size
        pad = 200
        frames_out = (keep + 159) // 160
        n_frames = min((keep + pad + 159) // 160, 480000 // 160)
        end = min(480000, (n_frames - 1) * 160 + pad)
        full = np.zeros(end, dtype=np.float64)
        full[:keep] = wave
        padded = np.pad(full, (pad, pad), mode="reflect")
        window = np.hanning(401)[:-1].astype(np.float64)
        frames = np.lib.stride_tricks.as_strided(
            padded, shape=(n_frames, 400), strides=(padded.strides[0] * 160, padded.strides[0])
        )
        spec = np.fft.rfft(frames * window, n=400, axis=1)
        power = spec.real ** 2 + spec.imag ** 2
        fb = asr_audio.mel_filter_bank()
        mel_ref = np.einsum("mf,tm->ft", fb, power, optimize=True)
        mel_ref = np.log10(np.maximum(mel_ref, 1e-10))
        mel_ref = np.maximum(mel_ref, mel_ref.max() - 8.0)
        mel_ref = (mel_ref + 4.0) / 4.0
        np.testing.assert_allclose(got, mel_ref[:, :frames_out].astype(np.float32), rtol=1e-6, atol=1e-6)


class TestDocLayoutFallback:
    def test_regions_output_contract_unchanged(self):
        assert hasattr(ocr_v4, "DocLayout")
        assert hasattr(ocr_v4, "regions")
        boxes = np.zeros((300, 4), dtype=np.float32)
        logits = np.full((300, 25), -10.0, dtype=np.float32)
        relative = np.zeros((300, 300), dtype=np.float32)
        successor = np.zeros((300, 300), dtype=np.float32)
        assert ocr_v4.regions(boxes, logits, relative, successor, (800, 800)) == []
