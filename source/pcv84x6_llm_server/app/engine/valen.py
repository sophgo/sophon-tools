"""Valen-Decision on the NPU: one forward in, typed answers out.

The dynamic and static runners share the request compiler, bbox_blocks mask,
M-RoPE indices, checkpoint heads and public answer format from tools/valen.
The static runner additionally preallocates image inputs and regresses only
the highest-scoring box. See valen_fused.py for the shape contract.

One loaded engine lives for the lifetime of a worker. The auxiliary gate
serializes requests and limits the number queued behind a running prefill.
"""

from __future__ import annotations

import ctypes
import logging
import os
import sys
import time
from pathlib import Path

from .cores import CoreList, core_kwargs, open_aux

logger = logging.getLogger("valen")

#: Where the executor lives inside the install tree. It is a plain directory of
#: sibling modules (``request``, ``valen_mask``, ``valen_heads``,
#: ``run_valen``) that import each other by bare name, which is why this is a
#: ``sys.path`` entry rather than a package import: the same files must remain
#: runnable as a script from a checkout, and that is how MYS-3180's acceptance
#: invoked them.
TOOLS_DIR = Path(__file__).resolve().parents[2] / "tools" / "valen"

#: The heads file's name, and the environment variable that overrides where it
#: is looked for. Next to the bmodel is the layout the board's own test
#: directory used (``/data/valen_test/{*.bmodel,heads.npz}``), so a model copied
#: there needs no extra step.
HEADS_NAME = "heads.npz"
HEADS_ENV = "CV84X6_VALEN_HEADS"

#: Valen's prompt-prefix rows are read out of the prefill graph, which only
#: exists when the engine records hidden rows. Set before the engine loads: the
#: flag is read once, statically, inside ``Engine::capture_rows``.
DEBUG_ENV = "LLM_DEBUG_HIDDEN"

#: The vision budget the validated bmodel was compiled with
#: (``--max_pixels 768,768`` at patch 16 and merge 2 -> 48 x 48 patches per
#: image side, 2304 patches, 576 merged tokens). Read from the graph at load
#: when the engine reports it, and this is the fallback.
DEFAULT_VIT_PATCHES = 2304

#: ``valen_media_kwargs`` from the checkpoint's ``config.json``: the image
#: processor's shortest/longest edge, in pixels. These decide how many
#: ``<|image_pad|>`` rows a picture expands to, so they must equal what the
#: official reference used or the board answers a different prompt.
MIN_PIXELS = 65536
MAX_PIXELS = 1638400

#: The Qwen3.5 vocabulary size the Valen checkpoint extends (248044 base plus
#: the vision/audio/tts special tokens). Passed to the engine as its token-range
#: guard: a token id past the embedding table would read out of bounds.
VOCAB_SIZE = 248320


class ValenUnavailable(RuntimeError):
    """The library or the model cannot serve a decision request at all."""


class ValenRequestError(ValueError):
    """The request cannot be served as sent (bad media, too long, bad type)."""


def _tools():
    """Import the executor's modules, once, by their own names.

    ``tools/valen``'s modules import each other bare (``import valen_mask``),
    which is how the acceptance runs invoked them. Keeping that convention means
    the service and the cross-check script execute the same code with no
    packaging shim in between.
    """
    if str(TOOLS_DIR) not in sys.path:
        sys.path.insert(0, str(TOOLS_DIR))
    import request as valen_request
    import run_valen
    import valen_heads

    return valen_request, run_valen, valen_heads


def _bind_engine_facts(lib) -> None:
    """Register the prototype of every ``llm_engine_*`` accessor this module calls.

    ``run_valen.bind`` registers the calls the *script* makes; a script never
    asks the engine how wide its hidden size is, because its caller passes those
    on the command line. This module does ask, and ctypes' default prototype --
    no ``argtypes``, so a Python ``int`` is passed as a 32-bit C ``int`` --
    truncates the 64-bit engine handle and segfaults on the first accessor.
    Registering them here is what makes the difference between "works" and
    "SIGSEGV immediately after a successful load".
    """
    vp = ctypes.c_void_p
    for name in ("hidden_size", "context_length", "max_input_length",
                 "vit_max_patches", "fault"):
        fn = getattr(lib, f"llm_engine_{name}", None)
        if fn is not None:
            fn.argtypes = [vp]
            fn.restype = ctypes.c_int
    lib.llm_engine_set_vocab_size.argtypes = [vp, ctypes.c_int]


def heads_path(model_path: str) -> Path:
    """Where this model's decision heads are.

    ``CV84X6_VALEN_HEADS`` wins, then ``heads.npz`` beside the bmodel. Shipped
    installations put both in the model directory, which is also what makes a
    model directory self-contained: the .bmodel is the backbone and the .npz is
    the two heads, and they are only meaningful together.
    """
    override = os.environ.get(HEADS_ENV)
    if override:
        return Path(override)
    return Path(model_path).parent / HEADS_NAME


class ValenEngine:
    """The loaded bmodel plus the heads and the tokenizer: one per worker."""

    def __init__(self, model_path: str, config_dir: str, lib_path: str,
                 dev_id: int = 0, heads: str | None = None, *, core_list: CoreList = None):
        valen_request, runner, valen_heads = _tools()
        self._valen_request = valen_request
        self._runner = runner
        heads_file = Path(heads) if heads else heads_path(model_path)
        if not heads_file.is_file():
            raise ValenUnavailable(
                f"decision heads not found: {heads_file}. A Valen model directory "
                f"needs both the .bmodel and {HEADS_NAME} (export with "
                "tools/valen/export_heads.py), or set " + HEADS_ENV)
        if not Path(lib_path).is_file():
            raise ValenUnavailable(f"engine library not found: {lib_path}")
        # The executor reads the tokenizer from the model's own config
        # directory. Valen ships a tokenizer.json that is *not* interchangeable
        # with Qwen3.5's (different merge table and pretokenizer), so a
        # fall-back to the chat config would tokenise a different prompt.
        tokenizer_file = Path(config_dir) / "tokenizer.json"
        if not tokenizer_file.is_file():
            raise ValenUnavailable(
                f"tokenizer.json not found in {config_dir}; the decisions kind needs "
                "Valen's own tokenizer (model-config/valen_decision)")

        self.heads = valen_heads.load(str(heads_file))
        self.heads_file = heads_file
        self.lib = runner.bind(lib_path)
        from .embed_fused import has_graph

        self._fused = None
        if has_graph(model_path, "valen_tokens"):
            from .valen_fused import FusedValen

            self.tokenizer = self._load_tokenizer(tokenizer_file)
            begin = time.monotonic()
            self._fused = FusedValen(self.lib, model_path, dev_id, self.tokenizer,
                                     self.heads, valen_request, runner, MIN_PIXELS, MAX_PIXELS,
                                     **core_kwargs(core_list))
            self.valen = self._fused
            self.load_seconds = time.monotonic() - begin
            # These limits are checked against all graph signatures at open.
            self.hidden, self.context_length = 1024, 2048
            self.vocab, self.vit_patches = VOCAB_SIZE, DEFAULT_VIT_PATCHES
            return
        _bind_engine_facts(self.lib)
        # Before the load: capture_rows reads this once, statically, and a
        # prefill without it returns no rows at all.
        os.environ[DEBUG_ENV] = "2"
        message = ctypes.c_char_p()
        begin = time.monotonic()
        engine = open_aux(
            self.lib, "llm_engine_load", core_list,
            str(model_path).encode(), int(dev_id), ctypes.byref(message))
        if not engine:
            raise ValenUnavailable("engine load failed: " + runner.err(message))
        self.engine = engine
        self.load_seconds = time.monotonic() - begin
        self.hidden = int(self.lib.llm_engine_hidden_size(engine)) or 1024
        # ``set_vocab_size`` is the engine's token-range guard; the width comes
        # from the embedding table, which the bmodel knows and this does not.
        # 248320 is the pinned Qwen3.5 vocabulary the Valen checkpoint extends
        # (248044 base + the vision/audio/tts special tokens).
        self.vocab = VOCAB_SIZE
        self.lib.llm_engine_set_vocab_size(engine, self.vocab)
        self.context_length = int(self.lib.llm_engine_context_length(engine))
        self.vit_patches = int(self.lib.llm_engine_vit_max_patches(engine)
                               or DEFAULT_VIT_PATCHES)
        self.tokenizer = self._load_tokenizer(tokenizer_file)
        self.valen = runner.ValenRunner(
            self.lib, engine, self.heads, self.tokenizer,
            hidden=self.hidden, vit_patches=self.vit_patches,
            min_pixels=MIN_PIXELS, max_pixels=MAX_PIXELS)
        logger.info("valen engine loaded in %.1fs (hidden=%d, seq=%d, vit=%d patches)",
                    self.load_seconds, self.hidden, self.context_length,
                    self.vit_patches)

    def _load_tokenizer(self, path: Path):
        try:
            return self._valen_request.load_tokenizer(str(path))
        except ImportError as exc:
            raise ValenUnavailable(
                "the decisions engine needs the `tokenizers` package on the board; "
                f"it ships in vendor/: {exc}") from exc

    @property
    def fault(self) -> bool:
        if self._fused is not None:
            return self._fused.fault
        return bool(self.lib.llm_engine_fault(self.engine))

    def close(self) -> None:
        if getattr(self, "_fused", None) is not None:
            self._fused.close()
        elif getattr(self, "engine", None):
            self.lib.llm_engine_free(self.engine)
            self.engine = None

    def predict(self, request) -> dict:
        """One request through the executor; raises on anything it cannot serve."""
        return self.valen.predict(request)


class ValenBackend:
    """The worker-facing backend: one engine, one request at a time.

    ``kind`` is what the worker's op table and the manager route on. There is no
    scheduler, no prefix cache and no snapshot store: a decision request is one
    prefill and nothing is carried between requests, so the machinery the chat
    kinds need would be state with no reader.
    """

    kind = "decisions"
    supports_vision = True

    def __init__(self, model_path: str, config_dir: str, model_id: str,
                 lib_path: str | None = None, dev_id: int = 0,
                 max_queue: int = 16, *, core_list: CoreList = None) -> None:
        from .aux_backend import AUX_TEXT_MAX_QUEUE, _run_whole, _Serialised

        self._model_id = model_id
        self._engine = ValenEngine(
            model_path, config_dir, lib_path or _default_lib_path(), dev_id, **core_kwargs(core_list))
        try:
            # Same admission as the other auxiliary engines: one running, one
            # waiting. A decision request is a single NPU forward, so a deeper
            # queue would only hold prompt bytes in the board's 2.6 GB of RAM.
            self._gate = _Serialised(min(max_queue, AUX_TEXT_MAX_QUEUE))
        except BaseException:
            self._engine.close()
            raise
        self._run_whole = _run_whole

    @property
    def model_id(self) -> str:
        return self._model_id

    @property
    def max_prompt_length(self) -> int:
        return self._engine.context_length

    @property
    def context_length(self) -> int:
        return self._engine.context_length

    @property
    def hidden_size(self) -> int:
        return self._engine.hidden

    @property
    def load_seconds(self) -> float:
        return self._engine.load_seconds

    @property
    def fault(self) -> bool:
        return self._engine.fault

    async def decisions(self, request) -> dict:
        """Serve one ``{input, questions}`` request."""
        from .aux_backend import AuxBusy, AuxRequestError

        try:
            return await self._run_whole(self._gate, self._engine.predict, request)
        except (AuxBusy, AuxRequestError):
            raise
        except (ValueError, KeyError) as exc:
            # The executor refuses a request in the request's own terms: media
            # it cannot read, a question type the port does not have, more
            # images than it was given. That is a 400, not a broken model.
            raise AuxRequestError(str(exc)) from exc

    async def close(self) -> None:
        self._engine.close()


def _default_lib_path() -> str:
    return os.environ.get("CV84X6_LLM_LIB") or os.path.join(
        os.path.dirname(__file__), "..", "..", "lib", "libcv84x6_llm.so")
