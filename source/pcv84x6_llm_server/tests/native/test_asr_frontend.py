"""Regression tests for the NumPy front end feeding the static ASR ABI."""

from unittest.mock import patch

import numpy as np
import pytest

from app.engine import asr_audio as audio
from app.engine import asr_prompt as prompt


@pytest.mark.parametrize("size", [1, 159, 160, 161, 48001, 479960, 480000, 480001])
def test_sparse_mel_matches_dense_padded_reference(size):
    samples = np.random.default_rng(size).standard_normal(size).astype(np.float32)
    samples[-1] = 500.0  # the peak can fall outside the returned slice
    dense = np.zeros(audio.N_SAMPLES, dtype=np.float64)
    n = min(size, dense.size)
    dense[:n] = samples[:n]
    padded = np.pad(dense, audio.N_FFT // 2, mode="reflect")
    rows = np.lib.stride_tricks.sliding_window_view(padded, audio.N_FFT)[::audio.HOP_LENGTH]
    spec = np.fft.rfft(rows[:-1] * np.hanning(audio.N_FFT + 1)[:-1], axis=-1).astype(np.complex64)
    power = np.abs(spec, dtype=np.float64) ** 2
    mel = np.log10(np.maximum(power @ audio.mel_filter_bank(), audio.MEL_FLOOR))
    mel = (np.maximum(mel, mel.max() - 8) + 4) / 4
    valid = (n + audio.HOP_LENGTH - 1) // audio.HOP_LENGTH
    np.testing.assert_allclose(audio.log_mel(samples), mel[:valid].T, atol=1e-6)


def test_short_segment_fft_work_and_chunk_order():
    samples = np.zeros(audio.SAMPLE_RATE, np.float32)
    assert np.shares_memory(audio.resample(samples, audio.SAMPLE_RATE), samples)
    with patch.object(np.fft, "rfft", wraps=np.fft.rfft) as fft:
        audio.log_mel(samples)
        assert sum(c.args[0].shape[0] for c in fft.call_args_list) <= 102
    feats = np.arange(128 * 3000, dtype=np.float32).reshape(128, 3000)
    packed = prompt.chunk_features(feats, 100)
    assert packed.flags.c_contiguous
    np.testing.assert_array_equal(packed, np.stack(np.split(feats, 30, axis=1)))


@pytest.mark.parametrize("rate", [8000, 11025, 22050, 44100, 48000, 96000])
def test_strided_resampling_preserves_phase_and_tail(rate):
    samples = np.random.default_rng(rate).normal(size=1003)
    table, half, up, down = audio._phase_table(rate, audio.SAMPLE_RATE)
    positions = np.arange((len(samples) * up + down - 1) // down) * down
    whole, phase = np.divmod(positions, up)
    padded = np.pad(samples, (half, half))
    indices = whole[:, None] + np.arange(1, 2 * half + 1)
    wanted = np.sum(padded[indices] * table[phase], axis=1)
    np.testing.assert_allclose(audio.resample(samples, rate), wanted, atol=2e-7)
