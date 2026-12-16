"""FireRedASR2-AED native CV84X6 engine wrapper and ASR service backend.

Zero runtime dependency on ``torch``, ``torchaudio``, ``kaldiio``,
``kaldi_native_fbank``, or ``sentencepiece`` on the board.
"""

from __future__ import annotations

import asyncio
import ctypes
import os
import threading
import time
from dataclasses import dataclass
from pathlib import Path
from typing import AsyncIterator

import numpy as np

from .cores import CoreList, core_kwargs, open_aux
from .aux_backend import (
    MAX_AUDIO_SECONDS,
    MIN_AUDIO_SECONDS,
    AsrStreaming,
    AuxRequestError,
    _RawSegment,
    _Serialised,
    _default_lib_path,
    _run_uninterruptible,
)
from .aux_native import AuxNativeError
from .firered_asr2_fe import (
    DEFAULT_MAX_SEGMENT_SECONDS,
    DEFAULT_MIN_SEGMENT_SECONDS,
    DEFAULT_SEARCH_WINDOW_SECONDS,
    SAMPLE_RATE,
    FireRedDict,
    KaldiCmvn,
    extract_fbank_cmvn,
    plan_audio_segments,
)

_P = ctypes.POINTER
_c_int_p = _P(ctypes.c_int)
_c_float_p = _P(ctypes.c_float)
_c_double_p = _P(ctypes.c_double)
_c_char_p_p = _P(ctypes.c_char_p)

_MAX_BUCKETS = 16


@dataclass(frozen=True)
class FireRedTimings:
    """Per-segment native timing telemetry returned by ``FireRedAsr2NativeEngine``."""

    bucket_index: int
    bucket_t_in: int
    bucket_t_enc: int
    valid_frames: int
    enc_valid_len: int
    decode_steps: int
    encoder_ms: float
    cross_kv_ms: float
    decoder_ms: float
    total_ms: float


class _FireRedLib:
    """ctypes signature bindings for ``cv_firered_asr2_*`` in ``libcv84x6_llm.so``."""

    def __init__(self, path: str) -> None:
        self.lib = ctypes.CDLL(path)
        c = self.lib
        missing = [
            name
            for name in (
                "cv_firered_asr2_create",
                "cv_firered_asr2_destroy",
                "cv_firered_asr2_info",
                "cv_firered_asr2_transcribe",
                "cv_firered_asr2_timings",
            )
            if not hasattr(c, name)
        ]
        if missing:
            raise AuxNativeError(
                f"{path} 缺少 FireRedASR2 ABI（{'、'.join(missing)}）；"
                "请用本版本重新编译 libcv84x6_llm.so"
            )
        err = _c_char_p_p
        c.cv_firered_asr2_create.argtypes = [ctypes.c_char_p, ctypes.c_int, err]
        c.cv_firered_asr2_create.restype = ctypes.c_void_p
        c.cv_firered_asr2_destroy.argtypes = [ctypes.c_void_p]
        c.cv_firered_asr2_destroy.restype = None
        c.cv_firered_asr2_info.argtypes = [
            ctypes.c_void_p,
            _c_int_p,
            _c_int_p,
            _c_int_p,
            _c_int_p,
            _c_int_p,
            _c_int_p,
            _c_int_p,
            _c_int_p,
            _c_int_p,
            _c_int_p,
            _c_int_p,
            ctypes.c_int,
        ]
        c.cv_firered_asr2_info.restype = ctypes.c_int
        c.cv_firered_asr2_transcribe.argtypes = [
            ctypes.c_void_p,
            _c_float_p,
            ctypes.c_int,
            ctypes.c_int,
            ctypes.c_int,
            ctypes.c_int,
            ctypes.c_int,
            ctypes.c_int,
            ctypes.c_float,
            ctypes.c_float,
            ctypes.c_float,
            _c_int_p,
            ctypes.c_int,
            _c_int_p,
            err,
        ]
        c.cv_firered_asr2_transcribe.restype = ctypes.c_int
        c.cv_firered_asr2_timings.argtypes = [
            ctypes.c_void_p,
            _c_int_p,
            _c_int_p,
            _c_int_p,
            _c_int_p,
            _c_int_p,
            _c_int_p,
            _c_double_p,
            _c_double_p,
            _c_double_p,
            _c_double_p,
        ]
        c.cv_firered_asr2_timings.restype = None

    @staticmethod
    def error(err_ptr: ctypes.c_char_p | None) -> str:
        if err_ptr is not None and err_ptr.value:
            return err_ptr.value.decode("utf-8", "replace")
        return "unknown firered_asr2 engine error"


class FireRedAsr2NativeEngine:
    """Thin thread-safe ctypes handle over ``cv84x6::FireRedAsr2Engine``."""

    def __init__(self, model_path: str, lib_path: str, dev_id: int = 0, *, core_list: CoreList = None) -> None:
        self._lib = _FireRedLib(lib_path)
        self._lock = threading.Lock()
        err = ctypes.c_char_p()
        handle = open_aux(
            self._lib.lib, "cv_firered_asr2_create", core_list,
            model_path.encode("utf-8"), int(dev_id), ctypes.byref(err))
        if not handle:
            raise AuxNativeError(self._lib.error(err))
        self._handle = handle

        feat_dim = ctypes.c_int(0)
        d_model = ctypes.c_int(0)
        num_dec_layers = ctypes.c_int(0)
        num_heads = ctypes.c_int(0)
        max_dec_len = ctypes.c_int(0)
        vocab_size = ctypes.c_int(0)
        has_logits = ctypes.c_int(0)
        using_ion_mmap = ctypes.c_int(0)
        num_buckets = ctypes.c_int(0)
        bucket_t_in = (ctypes.c_int * _MAX_BUCKETS)()
        bucket_t_enc = (ctypes.c_int * _MAX_BUCKETS)()

        rc = self._lib.lib.cv_firered_asr2_info(
            handle,
            ctypes.byref(feat_dim),
            ctypes.byref(d_model),
            ctypes.byref(num_dec_layers),
            ctypes.byref(num_heads),
            ctypes.byref(max_dec_len),
            ctypes.byref(vocab_size),
            ctypes.byref(has_logits),
            ctypes.byref(using_ion_mmap),
            ctypes.byref(num_buckets),
            bucket_t_in,
            bucket_t_enc,
            _MAX_BUCKETS,
        )
        if rc != 0:
            self.close()
            raise AuxNativeError("cv_firered_asr2_info failed on freshly loaded model")

        self.feat_dim = int(feat_dim.value)
        self.d_model = int(d_model.value)
        self.num_dec_layers = int(num_dec_layers.value)
        self.num_heads = int(num_heads.value)
        self.max_dec_len = int(max_dec_len.value)
        self.vocab_size = int(vocab_size.value)
        self.has_logits = bool(has_logits.value)
        self.using_ion_mmap = bool(using_ion_mmap.value)
        nb = min(int(num_buckets.value), _MAX_BUCKETS)
        self.bucket_t_in = [int(bucket_t_in[i]) for i in range(nb)]
        self.bucket_t_enc = [int(bucket_t_enc[i]) for i in range(nb)]
        self.max_frames = max(self.bucket_t_in) - 6 if self.bucket_t_in else 3000

    def close(self) -> None:
        handle, self._handle = getattr(self, "_handle", None), None
        if handle:
            self._lib.lib.cv_firered_asr2_destroy(handle)

    def transcribe_features(
        self,
        feats: np.ndarray,
        *,
        sos_id: int = 3,
        eos_id: int = 4,
        max_dec_len: int = 0,
        beam_size: int = 1,
        softmax_smoothing: float = 1.25,
        length_penalty: float = 0.6,
        eos_penalty: float = 1.0,
    ) -> tuple[list[int], FireRedTimings]:
        if self._handle is None:
            raise AuxNativeError("firered_asr2 engine is closed")
        arr = np.ascontiguousarray(feats, dtype=np.float32)
        if arr.ndim != 2 or arr.shape[0] <= 0 or arr.shape[1] != self.feat_dim:
            raise AuxNativeError(
                f"特征维度应为 [T>0, {self.feat_dim}]，实际 {arr.shape}"
            )
        cap = max(1, self.max_dec_len)
        out_buf = (ctypes.c_int * cap)()
        out_len = ctypes.c_int(0)
        err = ctypes.c_char_p()
        with self._lock:
            rc = self._lib.lib.cv_firered_asr2_transcribe(
                self._handle,
                arr.ctypes.data_as(_c_float_p),
                int(arr.shape[0]),
                int(arr.shape[1]),
                int(sos_id),
                int(eos_id),
                int(max_dec_len),
                int(beam_size),
                ctypes.c_float(softmax_smoothing),
                ctypes.c_float(length_penalty),
                ctypes.c_float(eos_penalty),
                out_buf,
                cap,
                ctypes.byref(out_len),
                ctypes.byref(err),
            )
            if rc != 0:
                raise AuxNativeError(self._lib.error(err))
            timings = self._read_timings_locked()
        n = min(int(out_len.value), cap)
        return [int(out_buf[i]) for i in range(n)], timings

    def _read_timings_locked(self) -> FireRedTimings:
        bi = ctypes.c_int(0)
        btin = ctypes.c_int(0)
        btenc = ctypes.c_int(0)
        vf = ctypes.c_int(0)
        evl = ctypes.c_int(0)
        ds = ctypes.c_int(0)
        ems = ctypes.c_double(0.0)
        cms = ctypes.c_double(0.0)
        dms = ctypes.c_double(0.0)
        tms = ctypes.c_double(0.0)
        self._lib.lib.cv_firered_asr2_timings(
            self._handle,
            ctypes.byref(bi),
            ctypes.byref(btin),
            ctypes.byref(btenc),
            ctypes.byref(vf),
            ctypes.byref(evl),
            ctypes.byref(ds),
            ctypes.byref(ems),
            ctypes.byref(cms),
            ctypes.byref(dms),
            ctypes.byref(tms),
        )
        return FireRedTimings(
            bucket_index=int(bi.value),
            bucket_t_in=int(btin.value),
            bucket_t_enc=int(btenc.value),
            valid_frames=int(vf.value),
            enc_valid_len=int(evl.value),
            decode_steps=int(ds.value),
            encoder_ms=float(ems.value),
            cross_kv_ms=float(cms.value),
            decoder_ms=float(dms.value),
            total_ms=float(tms.value),
        )


def resolve_firered_assets(model_path: str, config_dir: str) -> tuple[Path, Path]:
    """Locate ``cmvn.ark`` and ``dict.txt`` beside ``config_dir`` or ``model_path``."""
    model_parent = Path(model_path).resolve().parent if model_path else Path(".")
    candidates = []
    if config_dir:
        cpath = Path(config_dir)
        candidates.append(cpath)
        candidates.append(cpath.parent)
    candidates.extend([model_parent, model_parent / "config"])

    cmvn_file: Path | None = None
    dict_file: Path | None = None
    for d in candidates:
        if cmvn_file is None and (d / "cmvn.ark").is_file():
            cmvn_file = d / "cmvn.ark"
        if dict_file is None and (d / "dict.txt").is_file():
            dict_file = d / "dict.txt"
    if cmvn_file is None or dict_file is None:
        missing = []
        if cmvn_file is None:
            missing.append("cmvn.ark")
        if dict_file is None:
            missing.append("dict.txt")
        raise FileNotFoundError(
            f"FireRedASR2 缺少资源文件 {', '.join(missing)}（已检查 {config_dir} 与 {model_parent}）"
        )
    return cmvn_file, dict_file


def _env_int(name: str, default: int) -> int:
    raw = os.environ.get(name)
    if not raw:
        return default
    try:
        return int(raw.strip())
    except ValueError:
        return default


def _env_float(name: str, default: float) -> float:
    raw = os.environ.get(name)
    if not raw:
        return default
    try:
        return float(raw.strip())
    except ValueError:
        return default


class FireRedAsr2Backend(AsrStreaming):
    """FireRedASR2-AED on CV84X6 behind the service's ``kind='asr'`` RPC surface.

    Subclasses :class:`AsrStreaming` so ``/v1/audio/transcriptions`` and
    ``/api/apps/asr/transcriptions/stream`` share the exact same silence-aware
    segmentation plan, transcript joiner, admission queue, and cancellation
    semantics.
    """

    kind = "asr"
    supports_vision = False

    def __init__(
        self,
        model_path: str,
        config_dir: str,
        model_id: str,
        lib_path: str | None = None,
        dev_id: int = 0,
        max_queue: int = 16,
        *,
        core_list: CoreList = None,
        beam_size: int | None = None,
        softmax_smoothing: float | None = None,
        length_penalty: float | None = None,
        eos_penalty: float | None = None,
        max_segment_seconds: int | None = None,
    ) -> None:
        cmvn_path, dict_path = resolve_firered_assets(model_path, config_dir)
        self._model_id = model_id
        self._config_dir = config_dir
        self._cmvn = KaldiCmvn.from_file(cmvn_path)
        self._dict = FireRedDict.from_file(dict_path)
        self._engine = FireRedAsr2NativeEngine(
            model_path, lib_path or _default_lib_path(), dev_id, **core_kwargs(core_list)
        )
        try:
            self._gate = _Serialised(max_queue)
            self.hidden = self._engine.d_model
            self.seq_len = self._engine.max_dec_len
            max_bucket_s = max(5, int(self._engine.max_frames // 100))
            req_seg_s = (
                int(max_segment_seconds)
                if max_segment_seconds is not None
                else _env_int("CV_FIRERED_MAX_SEG_S", int(DEFAULT_MAX_SEGMENT_SECONDS))
            )
            self._max_segment_seconds = max(5, min(req_seg_s, max_bucket_s))
            self._beam_size = (
                int(beam_size)
                if beam_size is not None
                else _env_int("CV_FIRERED_BEAM_SIZE", 1)
            )
            self._softmax_smoothing = (
                float(softmax_smoothing)
                if softmax_smoothing is not None
                else _env_float("CV_FIRERED_SOFTMAX_SMOOTHING", 1.25)
            )
            self._length_penalty = (
                float(length_penalty)
                if length_penalty is not None
                else _env_float("CV_FIRERED_LENGTH_PENALTY", 0.6)
            )
            self._eos_penalty = (
                float(eos_penalty)
                if eos_penalty is not None
                else _env_float("CV_FIRERED_EOS_PENALTY", 1.0)
            )
            self.last_segment_timings: list[FireRedTimings] = []
        except BaseException:
            self._engine.close()
            raise

    @property
    def model_id(self) -> str:
        return self._model_id

    @property
    def max_prompt_length(self) -> int:
        return self._engine.max_frames

    @property
    def context_length(self) -> int:
        return self._engine.max_dec_len

    def _segment_plan(
        self, waveform, duration: float, seconds: int
    ) -> list[tuple[float, float]]:
        return plan_audio_segments(
            waveform,
            duration,
            max_segment_s=float(seconds),
            min_segment_s=min(DEFAULT_MIN_SEGMENT_SECONDS, float(seconds) * 0.5),
            search_window_s=min(DEFAULT_SEARCH_WINDOW_SECONDS, float(seconds) * 0.25),
            sample_rate=SAMPLE_RATE,
        )

    async def _prepare(
        self,
        audio: bytes,
        filename: str | None,
        language: str | None,
        prompt: str,
    ):
        from .asr_audio import UnsupportedAudio, decode_audio
        from .asr_prompt import normalize_language

        canonical = normalize_language(language)
        try:
            waveform, duration = await asyncio.to_thread(decode_audio, audio, filename)
        except UnsupportedAudio:
            raise
        except ValueError as exc:
            raise UnsupportedAudio(str(exc)) from exc
        if duration > MAX_AUDIO_SECONDS:
            raise AuxRequestError(
                f"音频时长 {duration:.1f} 秒超过上限 {MAX_AUDIO_SECONDS // 60} 分钟"
            )
        if duration < MIN_AUDIO_SECONDS:
            raise AuxRequestError(
                f"音频时长 {duration:.2f} 秒太短（至少 {MIN_AUDIO_SECONDS} 秒）"
            )
        return waveform, duration, canonical, self._max_segment_seconds

    async def iter_segments(
        self,
        waveform,
        duration: float,
        language: str | None,
        context: str,
        seconds: int,
    ) -> AsyncIterator[tuple[int, _RawSegment]]:
        del language, context  # FireRedASR2-AED handles zh/en/dialects automatically
        plan = self._segment_plan(waveform, duration, seconds)
        self.last_segment_timings = []
        total_samples = int(waveform.size)
        for index, (start, end) in enumerate(plan):
            s0 = max(0, min(total_samples, int(round(start * SAMPLE_RATE))))
            s1 = max(s0, min(total_samples, int(round(end * SAMPLE_RATE))))
            piece = waveform[s0:s1]
            feats = extract_fbank_cmvn(piece, self._cmvn, scale_int16=True)
            if feats.shape[0] == 0:
                yield index, _RawSegment(
                    start=start,
                    end=end,
                    text="",
                    tokens=[],
                    prompt_tokens=0,
                    completion_tokens=0,
                    infer_ms=0.0,
                )
                continue
            began = time.monotonic()
            text, tokens, pt, ct, tm = await _run_uninterruptible(
                self._gate, self._run_segment, feats
            )
            self.last_segment_timings.append(tm)
            yield index, _RawSegment(
                start=start,
                end=end,
                text=text,
                tokens=tokens,
                prompt_tokens=pt,
                completion_tokens=ct,
                infer_ms=(time.monotonic() - began) * 1000.0,
            )

    def _run_segment(
        self, feats: np.ndarray
    ) -> tuple[str, list[int], int, int, FireRedTimings]:
        tokens, tm = self._engine.transcribe_features(
            feats,
            sos_id=self._dict.sos_id,
            eos_id=self._dict.eos_id,
            max_dec_len=0,
            beam_size=self._beam_size,
            softmax_smoothing=self._softmax_smoothing,
            length_penalty=self._length_penalty,
            eos_penalty=self._eos_penalty,
        )
        text = self._dict.detokenize(tokens, lowercase=True)
        return text, tokens, max(1, tm.enc_valid_len), len(tokens), tm

    async def close(self) -> None:
        self._engine.close()
