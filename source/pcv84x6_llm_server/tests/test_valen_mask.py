"""Valen's block mask and request compiler must match the official pipeline.

Two things here are easy to get subtly wrong and impossible to notice from the
output alone, so both are pinned against the checkpoint's own code:

* ``valen_mask`` must reproduce ``forward_kwargs(mask="bbox_blocks")`` followed by
  ``segment_mask`` (see ``docs/valen-decision.md`` section 2). The rewrite that
  collapses every non-bbox question into one block is the part a naive
  per-question mask misses.
* ``request`` must compile a public ``{input, questions}`` request into exactly
  the token ids, segment ids and readout rows the official ``Compiler``
  produces. A single token of difference means the board answers a different
  question than the reference.

Neither needs a board or torch, so both run on any machine.
"""

from __future__ import annotations

import json
import sys
from pathlib import Path

import numpy as np
import pytest

ROOT = Path(__file__).resolve().parent.parent
TOOLS = ROOT / "tools" / "valen"
sys.path.insert(0, str(TOOLS))

import valen_mask as vm  # noqa: E402


# --- mask ------------------------------------------------------------------

def test_prefix_is_bidirectional_and_hidden_from_the_suffix():
    segments = np.array([-1, -1, -1, 1, 1, 0, 2])
    visible = vm.segment_mask(segments, 3)
    assert visible[0, 1] and visible[1, 0], "prefix attends within itself both ways"
    assert not visible[0, 3], "prefix must not see the question suffix"
    assert visible[3, 0] and visible[3, 1], "a question sees the whole prefix"
    assert not visible[3, 6], "questions are isolated from each other"
    assert visible[3, 5], "the glue row is visible to every question"


def test_bbox_blocks_collapses_every_decision_question_into_one_block():
    # Verified against forward_kwargs(mask="bbox_blocks"): segments 1 and 2 both
    # become 1 when neither is a bbox question.
    segments = np.array([-1, -1, 0, 1, 1, 2, 2])
    assert list(vm.collapse_bbox_blocks(segments, ())) == [-1, -1, 0, 1, 1, 1, 1]
    visible = vm.segment_mask(vm.collapse_bbox_blocks(segments, ()), 2)
    assert visible[3, 5], "collapsed decision questions share one block"

    # A declared bbox segment keeps its own id and stays isolated.
    assert list(vm.collapse_bbox_blocks(segments, (2,))) == [-1, -1, 0, 1, 1, 2, 2]
    visible = vm.segment_mask(vm.collapse_bbox_blocks(segments, (2,)), 2)
    assert visible[3, 4] and not visible[3, 5]


def test_glue_is_never_collapsed():
    # COMMON == 0 is not a question block; collapsing it would fuse the shared
    # suffix into question 1.
    segments = np.array([-1, 0, 1, 0, 2])
    assert list(vm.collapse_bbox_blocks(segments, ())) == [-1, 0, 1, 0, 1]


def test_additive_mask_uses_the_graph_dtype_range():
    mask = vm.additive_mask(np.array([-1, -1, 1, 1]), 2)
    assert mask.shape == (1, 1, 4, 4)
    assert mask[0, 0, 0, 2] == vm.NEGATIVE, "prefix->question hidden"
    assert mask[0, 0, 2, 0] == 0.0, "question->prefix visible"
    assert mask.dtype == np.float32


def test_padded_rows_keep_one_visible_key():
    # A row that hides everything would make the softmax divide by zero.
    segments = np.array([-1, -1, 1, 1])
    mask = vm.additive_mask(segments, 2, valid=np.array([True, True, True, False]))
    assert np.isfinite(mask).all()


# --- request compiler ------------------------------------------------------

def _official_plans():
    path = Path(__file__).resolve().parent / "valen_plans.json"
    if not path.is_file():
        pytest.skip("tests/valen_plans.json (official compiler output) not present")
    return json.loads(path.read_text())


def _tokenizer_dir():
    """A tokenizer.json to compile with, from the model config or the env."""
    import os
    candidate = os.environ.get("VALEN_TOKENIZER_DIR")
    if candidate and (Path(candidate) / "tokenizer.json").is_file():
        return Path(candidate)
    # `model-config/qwen3_5` is only present once the service package is
    # installed locally; the repository does not carry a 20 MB tokenizer.
    for directory in (ROOT / "model-config" / "qwen3_5",
                      Path("/opt/sophgo/cv84x6_llm_server/model-config/qwen3_5")):
        if (directory / "tokenizer.json").is_file():
            return directory
    return None


def test_request_compiler_matches_the_official_compiler():
    tokenizer_dir = _tokenizer_dir()
    if tokenizer_dir is None:
        pytest.skip("no tokenizer.json; set VALEN_TOKENIZER_DIR to run this check")
    try:
        import request as rq
    except Exception as exc:                                    # noqa: BLE001
        pytest.skip(f"request.py needs tokenizers: {exc}")

    tokenizer = rq.load_tokenizer(str(tokenizer_dir))
    plans = _official_plans()
    cases = plans.get("cases", {})
    if not cases:
        pytest.skip("valen_plans.json carries no cases")

    failures = []
    for name, case in cases.items():
        problems = rq.verify(tokenizer, case["request"], case["plan"])
        if problems:
            failures.append(f"{name}: " + "; ".join(problems))
    assert not failures, "\n".join(failures)
