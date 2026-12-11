"""Pure-numpy frontend, CMVN, dict detokenizer and silence segmenter for FireRedASR2-AED.

Zero runtime dependency on ``torch``, ``torchaudio``, ``kaldiio``,
``kaldi_native_fbank``, or ``sentencepiece`` on the CV84X6 board.

Numerical contract (verified against official ``FireRedASR2S``
``ASRFeatExtractor`` + ``kaldi_native_fbank`` + ``kaldiio``):
- 16 kHz mono PCM scaled to int16 range (``[-32768, 32767]``)
- 80-dim Kaldi log-mel Fbank: 25 ms (400) frame length, 10 ms (160) frame shift,
  ``snip_edges=True``, ``dither=0.0``, ``remove_dc_offset=True``,
  ``preemph_coeff=0.97`` (Kaldi style: ``x[0] *= 1 - 0.97``), Povey window,
  512-pt FFT power spectrum, Kaldi Mel filterbank (20 Hz .. 8000 Hz),
  ``ln(max(mel, FLT_EPSILON))``
- Kaldi binary/text ``cmvn.ark`` mean & inverse-std normalization
- ``dict.txt`` ID-to-text detokenization matching ``ChineseCharEnglishSpmTokenizer``
"""

from __future__ import annotations

import math
import re
import struct
from dataclasses import dataclass
from functools import lru_cache
from pathlib import Path
from typing import Sequence

import numpy as np

SAMPLE_RATE = 16000
NUM_MEL_BINS = 80
FRAME_LENGTH = 400      # 25 ms @ 16 kHz
FRAME_SHIFT = 160       # 10 ms @ 16 kHz
PADDED_FFT_SIZE = 512   # next power of 2 >= 400
PREEMPH_COEFF = 0.97
LOW_FREQ = 20.0
HIGH_FREQ = 8000.0      # Nyquist for 16 kHz
INT16_SCALE = 32768.0
_FLT_EPS = float(np.finfo(np.float32).eps)
_FBANK_BLOCK_FRAMES = 2048

#: Default maximum audio duration per static encoder call (seconds).
DEFAULT_MAX_SEGMENT_SECONDS = 30.0
#: Minimum chunk duration when splitting long audio at silence valleys.
DEFAULT_MIN_SEGMENT_SECONDS = 10.0
#: Trailing search window before ``max_segment_s`` to locate a pause/valley.
DEFAULT_SEARCH_WINDOW_SECONDS = 6.0

_SPECIAL_STRIP_RE = re.compile(r"(<blank>)|(<sil>)")
_SPM_SPACE = "\u2581"


# ---------------------------------------------------------------------------
# Kaldi CMVN (cmvn.ark)
# ---------------------------------------------------------------------------

@dataclass(frozen=True)
class KaldiCmvn:
    """Global mean and inverse standard deviation parsed from Kaldi ``cmvn.ark``."""

    dim: int
    means: np.ndarray        # float64 [dim]
    inv_std: np.ndarray      # float64 [dim]
    count: float

    @classmethod
    def from_file(cls, path: str | Path) -> "KaldiCmvn":
        raw = Path(path).read_bytes()
        mat = _parse_kaldi_matrix(raw)
        if mat.ndim != 2 or mat.shape[0] != 2 or mat.shape[1] < 2:
            raise ValueError(
                f"cmvn.ark 矩阵维度异常：期望 (2, dim+1)，实际 {mat.shape}"
            )
        dim = int(mat.shape[1] - 1)
        count = float(mat[0, dim])
        if not math.isfinite(count) or count < 1.0:
            raise ValueError(f"cmvn.ark 帧计数无效：{count}")
        means = mat[0, :dim].astype(np.float64) / count
        variance = (mat[1, :dim].astype(np.float64) / count) - means * means
        variance = np.maximum(variance, 1e-20)
        inv_std = 1.0 / np.sqrt(variance)
        return cls(dim=dim, means=means, inv_std=inv_std, count=count)

    def apply(self, feats: np.ndarray) -> np.ndarray:
        """Apply ``(x - means) * inv_std`` and return contiguous float32."""
        arr = np.asarray(feats, dtype=np.float64)
        if arr.ndim != 2 or arr.shape[1] != self.dim:
            raise ValueError(
                f"CMVN 特征维度不匹配：期望 (*, {self.dim})，实际 {arr.shape}"
            )
        if arr.shape[0] == 0:
            return np.zeros((0, self.dim), dtype=np.float32)
        out = (arr - self.means[None, :]) * self.inv_std[None, :]
        return np.ascontiguousarray(out, dtype=np.float32)


def _parse_kaldi_matrix(data: bytes) -> np.ndarray:
    """Parse a Kaldi matrix from binary (``\\x00BDM``/``\\x00BFM``) or text format."""
    if not data:
        raise ValueError("cmvn.ark 文件为空")

    # Binary format (optionally preceded by a single archive key + space).
    b_idx = data.find(b"\x00B")
    if b_idx != -1 and b_idx <= 64:
        pos = b_idx + 2
        if pos + 3 > len(data):
            raise ValueError("cmvn.ark 二进制头截断")
        tag = data[pos:pos + 3]
        if tag == b"DM ":
            dtype = np.float64
            itemsize = 8
        elif tag == b"FM ":
            dtype = np.float32
            itemsize = 4
        else:
            raise ValueError(f"不支持的 Kaldi 矩阵类型：{tag!r}")
        pos += 3
        if pos + 10 > len(data) or data[pos] != 4 or data[pos + 5] != 4:
            raise ValueError("cmvn.ark 维度头格式错误")
        rows = struct.unpack_from("<i", data, pos + 1)[0]
        cols = struct.unpack_from("<i", data, pos + 6)[0]
        pos += 10
        if rows <= 0 or cols <= 0:
            raise ValueError(f"cmvn.ark 维度非法：({rows}, {cols})")
        need = rows * cols * itemsize
        if pos + need > len(data):
            raise ValueError(
                f"cmvn.ark 数据截断：需要 {need} 字节，剩余 {len(data) - pos}"
            )
        return np.frombuffer(data, dtype=dtype, count=rows * cols, offset=pos).reshape(
            rows, cols
        ).copy()

    # Text format fallback: "[ row0 \n row1 ]"
    text = data.decode("utf-8", errors="strict")
    lb = text.find("[")
    rb = text.rfind("]")
    if lb == -1 or rb == -1 or rb <= lb:
        raise ValueError("无法解析 cmvn.ark（非 Kaldi 二进制或文本矩阵）")
    body = text[lb + 1:rb].strip()
    rows_list: list[list[float]] = []
    for line in body.splitlines():
        parts = line.strip().split()
        if parts:
            rows_list.append([float(v) for v in parts])
    if not rows_list:
        raise ValueError("cmvn.ark 文本矩阵为空")
    return np.asarray(rows_list, dtype=np.float64)


# ---------------------------------------------------------------------------
# Kaldi 80-dim Fbank
# ---------------------------------------------------------------------------

@lru_cache(maxsize=4)
def _povey_window(frame_length: int = FRAME_LENGTH) -> np.ndarray:
    """Kaldi Povey window: ``(0.5 - 0.5*cos(2*pi*n/(N-1)))**0.85``."""
    n = np.arange(frame_length, dtype=np.float64)
    a = 2.0 * math.pi / float(frame_length - 1)
    win = np.power(0.5 - 0.5 * np.cos(a * n), 0.85)
    return win.astype(np.float32)


@lru_cache(maxsize=4)
def kaldi_mel_filterbank(
    num_bins: int = NUM_MEL_BINS,
    padded_window_size: int = PADDED_FFT_SIZE,
    sample_freq: float = float(SAMPLE_RATE),
    low_freq: float = LOW_FREQ,
    high_freq: float = HIGH_FREQ,
) -> np.ndarray:
    """Kaldi triangular Mel filterbank, shape ``[padded_window_size // 2 + 1, num_bins]``.

    Matches ``kaldi_native_fbank::MelBanks`` with ``is_librosa=False``,
    ``htk_mode=False``, ``vtln_warp=1.0``.
    """
    nyquist = 0.5 * sample_freq
    hi = nyquist + high_freq if high_freq <= 0.0 else high_freq

    def _hz_to_mel(f):
        return 1127.0 * np.log(1.0 + f / 700.0)

    mel_low = float(_hz_to_mel(low_freq))
    mel_high = float(_hz_to_mel(hi))
    mel_delta = (mel_high - mel_low) / float(num_bins + 1)

    num_fft_bins = padded_window_size // 2
    fft_bin_width = sample_freq / float(padded_window_size)
    freqs = np.arange(num_fft_bins, dtype=np.float64) * fft_bin_width
    mels = _hz_to_mel(freqs)

    bank = np.zeros((num_fft_bins + 1, num_bins), dtype=np.float32)
    for b in range(num_bins):
        left = mel_low + b * mel_delta
        center = mel_low + (b + 1) * mel_delta
        right = mel_low + (b + 2) * mel_delta
        up = (mels - left) / (center - left)
        down = (right - mels) / (right - center)
        bank[:num_fft_bins, b] = np.maximum(0.0, np.minimum(up, down)).astype(np.float32)
    return bank


@lru_cache(maxsize=4)
def _sparse_mel_bins(
    num_bins: int = NUM_MEL_BINS,
    sample_rate: int = SAMPLE_RATE,
    fft_size: int = PADDED_FFT_SIZE,
    low_freq: float = LOW_FREQ,
    high_freq: float = HIGH_FREQ,
) -> tuple[tuple[int, int, np.ndarray], ...]:
    """Compact non-zero ``(lo, hi, weights)`` spans for each triangular Mel bin.

    Kaldi's 80-bin triangular Mel filterbank is ~97% sparse (mean ~6 non-zero
    FFT bins per Mel channel). Computing ``pwr[:, lo:hi] @ weights`` per bin
    is bit-identical to dense ``pwr @ bank`` while avoiding unoptimized dense
    BLAS overhead on ARM64 SoCs (>10x faster on CV84X6).
    """
    bank = kaldi_mel_filterbank(
        num_bins=num_bins,
        padded_window_size=fft_size,
        sample_freq=float(sample_rate),
        low_freq=low_freq,
        high_freq=high_freq,
    )
    spans: list[tuple[int, int, np.ndarray]] = []
    for b in range(num_bins):
        nz = np.nonzero(bank[:, b])[0]
        if nz.size == 0:
            spans.append((0, 0, np.zeros((0,), dtype=np.float32)))
        else:
            lo, hi = int(nz[0]), int(nz[-1]) + 1
            spans.append((lo, hi, np.ascontiguousarray(bank[lo:hi, b], dtype=np.float32)))
    return tuple(spans)


def kaldi_fbank(
    waveform: np.ndarray,
    *,
    num_mel_bins: int = NUM_MEL_BINS,
    scale_int16: bool = True,
) -> np.ndarray:
    """Extract Kaldi 80-dim log-mel Fbank features from a 16 kHz mono waveform.

    Parameters
    ----------
    waveform:
        1-D audio samples. When ``scale_int16=True`` (default, for
        :func:`app.engine.asr_audio.decode_audio` float32 waveforms in
        ``[-1, 1]``), samples are multiplied by ``32768.0`` to match Kaldi /
        ``kaldiio.load_mat`` int16 PCM scale. Pass ``scale_int16=False`` if the
        input is already on int16 scale.

    Returns
    -------
    np.ndarray
        Contiguous ``float32`` array of shape ``[num_frames, num_mel_bins]``.
        Returns shape ``(0, num_mel_bins)`` if fewer than 400 samples (25 ms).
    """
    x = np.asarray(waveform, dtype=np.float32).ravel()
    if x.size < FRAME_LENGTH:
        return np.zeros((0, num_mel_bins), dtype=np.float32)
    if scale_int16:
        x = x * np.float32(INT16_SCALE)

    all_frames = np.lib.stride_tricks.sliding_window_view(x, FRAME_LENGTH)[::FRAME_SHIFT]
    n_frames = int(all_frames.shape[0])
    window = _povey_window(FRAME_LENGTH)
    sparse_mel = _sparse_mel_bins(num_bins=num_mel_bins)
    out = np.empty((n_frames, num_mel_bins), dtype=np.float32)

    one_minus_pre = np.float32(1.0 - PREEMPH_COEFF)
    pre_coeff = np.float32(PREEMPH_COEFF)
    eps = np.float32(_FLT_EPS)

    for start in range(0, n_frames, _FBANK_BLOCK_FRAMES):
        end = min(start + _FBANK_BLOCK_FRAMES, n_frames)
        frames = np.array(all_frames[start:end], dtype=np.float32, copy=True)

        # 1. Remove per-frame DC offset
        frames -= frames.mean(axis=1, keepdims=True)

        # 2. Kaldi pre-emphasis (first sample scaled by 1 - preemph_coeff)
        pre = np.empty_like(frames)
        pre[:, 0] = frames[:, 0] * one_minus_pre
        pre[:, 1:] = frames[:, 1:] - pre_coeff * frames[:, :-1]

        # 3. Povey window
        pre *= window[None, :]

        # 4. 512-point rfft -> power spectrum
        spec = np.fft.rfft(pre, n=PADDED_FFT_SIZE, axis=1)
        power = (
            spec.real.astype(np.float32) ** 2 + spec.imag.astype(np.float32) ** 2
        )

        # 5. Sparse Kaldi Mel filterbank + floored natural log
        mel = np.empty((end - start, num_mel_bins), dtype=np.float32)
        for b, (lo, hi, wts) in enumerate(sparse_mel):
            if hi > lo:
                mel[:, b] = power[:, lo:hi] @ wts
            else:
                mel[:, b] = 0.0
        out[start:end] = np.log(np.maximum(mel, eps))

    return out


def extract_fbank_cmvn(
    waveform: np.ndarray,
    cmvn: KaldiCmvn | None,
    *,
    scale_int16: bool = True,
) -> np.ndarray:
    """Compute Kaldi 80-dim Fbank and optionally apply CMVN."""
    feats = kaldi_fbank(waveform, num_mel_bins=NUM_MEL_BINS, scale_int16=scale_int16)
    if cmvn is not None and feats.shape[0] > 0:
        feats = cmvn.apply(feats)
    return feats


# ---------------------------------------------------------------------------
# Vocabulary / detokenizer (dict.txt, zero sentencepiece needed at inference)
# ---------------------------------------------------------------------------

class FireRedDict:
    """FireRedASR2-AED token dictionary (``dict.txt``) and detokenizer."""

    def __init__(self, id2word: list[str], word2id: dict[str, int]) -> None:
        self.id2word = id2word
        self.word2id = word2id
        self.blank_id = word2id.get("<blank>", 0)
        self.unk_id = word2id.get("<unk>", 1)
        self.pad_id = word2id.get("<pad>", 2)
        self.sos_id = word2id.get("<sos>", 3)
        self.eos_id = word2id.get("<eos>", 4)

    @classmethod
    def from_file(cls, path: str | Path) -> "FireRedDict":
        id2word: list[str] = []
        word2id: dict[str, int] = {}
        with open(path, encoding="utf-8") as fh:
            for i, line in enumerate(fh):
                parts = line.strip().split()
                if len(parts) >= 2:
                    word, idx = parts[0], int(parts[1])
                elif len(parts) == 1:
                    word, idx = parts[0], i
                else:
                    word, idx = " ", i
                if len(id2word) != idx:
                    raise ValueError(
                        f"dict.txt 行 {i + 1} 索引不连续：期望 {len(id2word)}，实际 {idx}"
                    )
                if word == "<space>":
                    word = " "
                word2id[word] = idx
                id2word.append(word)
        if not id2word:
            raise ValueError(f"dict.txt 为空：{path}")
        return cls(id2word, word2id)

    @property
    def vocab_size(self) -> int:
        return len(self.id2word)

    def detokenize(
        self,
        token_ids: Sequence[int],
        *,
        lowercase: bool = True,
    ) -> str:
        """Decode AED output token ids into final transcript text.

        Matches ``FireRedAsr2.transcribe`` + ``ChineseCharEnglishSpmTokenizer.detokenize``:
        - drops ``<sos>`` / ``<eos>`` / ``<pad>`` control ids if present
        - joins pieces with ``""``
        - replaces SentencePiece ``▁`` with ASCII space and strips edges
        - strips ``<blank>`` / ``<sil>``
        - lowercases by default (official FireRedASR2-AED convention)
        """
        skip = {self.sos_id, self.eos_id, self.pad_id}
        vocab = len(self.id2word)
        pieces: list[str] = []
        for raw_id in token_ids:
            tid = int(raw_id)
            if tid in skip:
                continue
            if 0 <= tid < vocab:
                pieces.append(self.id2word[tid])
        text = "".join(pieces).replace(_SPM_SPACE, " ").strip()
        text = _SPECIAL_STRIP_RE.sub("", text).strip()
        if lowercase:
            text = text.lower()
        return text


# ---------------------------------------------------------------------------
# Silence / energy-aware segmentation for long audio (> 30 s)
# ---------------------------------------------------------------------------

def plan_audio_segments(
    waveform: np.ndarray,
    duration: float,
    *,
    max_segment_s: float = DEFAULT_MAX_SEGMENT_SECONDS,
    min_segment_s: float = DEFAULT_MIN_SEGMENT_SECONDS,
    search_window_s: float = DEFAULT_SEARCH_WINDOW_SECONDS,
    sample_rate: int = SAMPLE_RATE,
) -> list[tuple[float, float]]:
    """Split ``waveform`` into contiguous ``(start, end)`` windows each ``<= max_segment_s``.

    For audio ``<= max_segment_s`` this returns ``[(0.0, duration)]`` without
    cutting. For longer audio, each cut point is chosen at the center of the
    lowest-energy 100 ms smoothed RMS valley inside
    ``[cur + max(min_segment_s, max_segment_s - search_window_s), cur + max_segment_s]``
    so cuts land on natural pauses instead of splitting words in half.
    """
    if duration <= 0.0 or max_segment_s <= 0.0:
        return []
    if duration <= max_segment_s:
        return [(0.0, float(duration))]

    x = np.asarray(waveform, dtype=np.float32).ravel()
    # 10 ms hop energy envelope (160 samples @ 16 kHz)
    hop = max(1, int(round(sample_rate * 0.01)))
    n_hops = x.size // hop
    if n_hops < 20:
        # Too few samples for energy analysis; fall back to fixed uniform cuts.
        out: list[tuple[float, float]] = []
        cur = 0.0
        while cur < duration - 1e-6:
            nxt = min(duration, cur + max_segment_s)
            out.append((cur, nxt))
            cur = nxt
        return out

    framed = x[: n_hops * hop].reshape(n_hops, hop)
    rms = np.sqrt(np.mean(framed * framed, axis=1) + 1e-12)
    # 100 ms moving average (10 frames) to find genuine pauses rather than zero-crossings
    k = min(10, rms.size)
    kernel = np.ones(k, dtype=np.float32) / float(k)
    smooth = np.convolve(rms, kernel, mode="same")

    low_offset = max(min(min_segment_s, max_segment_s * 0.5),
                     max_segment_s - max(0.5, search_window_s))
    segments: list[tuple[float, float]] = []
    cur = 0.0
    eps = 1e-6
    while duration - cur > max_segment_s + eps:
        lo_t = cur + low_offset
        hi_t = cur + max_segment_s
        lo_i = max(0, min(smooth.size - 1, int(round(lo_t * 100.0))))
        hi_i = max(lo_i + 1, min(smooth.size, int(round(hi_t * 100.0)) + 1))
        window = smooth[lo_i:hi_i]
        if window.size == 0 or float(window.max() - window.min()) < 1e-7:
            # Flat / pure silence region: take the full max_segment_s window
            cut = hi_t
        else:
            best_i = lo_i + int(np.argmin(window))
            cut = best_i / 100.0
            if cut <= cur + 0.5 or cut > hi_t:
                cut = hi_t
        segments.append((cur, cut))
        cur = cut
    if duration - cur > eps or not segments:
        segments.append((cur, float(duration)))
    return segments
