"""The mask the executor *submits* must be the official one, padded and all.

`test_valen_mask.py` pins the mask helper against `block_attention`. That is not
enough: the executor used to build its own mask from the raw segment ids and
never called the helper, so every multi-question case went to the NPU with a
mask that differed from the official `bbox_blocks` structure at thousands of
positions while the helper's own tests stayed green.

This test reproduces what `run_valen.run_case` hands to
`llm_session_set_prefill_visibility` — same padding to a 64-row multiple, same
PADDING segment ids, same validity column — and compares it, row by row, with
the official `segment_mask` applied to the official compiler's own segment ids.
It needs no board and no torch: the plans in `tests/valen_plans.json` are the
official compiler's output.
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


def executor_mask(plan, align=64):
    """Exactly what run_valen builds before calling set_prefill_visibility."""
    length = len(plan["input_ids"])
    pad = (-length) % align
    segments = list(plan["segments"]) + [vm.PADDING] * pad
    valid = np.zeros(len(segments), dtype=bool)
    valid[:length] = True
    visible = vm.segment_mask(vm.collapse_bbox_blocks(segments, plan.get("bbox_segments") or ()),
                              plan["prefix"], valid)
    return visible, length, pad


def official_mask(plan, align=64):
    """The official structure, transcribed from `block_attention.py`.

    Deliberately *not* a call into `valen_mask`: the point of this test is to
    cross-check the submitted matrix against an independent statement of the
    rule, so a wrong helper cannot make itself look right. Each line below is
    from `forward_kwargs` / `segment_mask`:

        suffix = segments > COMMON
        segments = where(suffix & ~isin(segments, bbox), 1, segments)
        ...
        visible = where(query_prefix, key_prefix, key_prefix | (sk == COMMON) | (sk == sq))
        visible &= valid_key
        visible[:, :, 0] |= ~visible.any(-1)
    """
    COMMON, PADDING = 0, -2
    length = len(plan["input_ids"])
    pad = (-length) % align
    segments = list(plan["segments"]) + [PADDING] * pad
    bbox = list(plan.get("bbox_segments") or ())
    segments = [1 if (s > COMMON and s not in bbox) else s for s in segments]

    total = len(segments)
    prefix = plan["prefix"]
    order = np.arange(total)
    valid_key = order < length                       # the official `lengths`
    in_prefix = order < prefix

    visible = np.zeros((total, total), dtype=bool)
    for row in range(total):
        for col in range(total):
            if in_prefix[row]:
                seen = in_prefix[col]
            else:
                seen = in_prefix[col] or segments[col] == COMMON or segments[col] == segments[row]
            visible[row, col] = seen and valid_key[col]
    for row in range(total):
        if not visible[row].any():
            visible[row, 0] = True
    return visible, length, pad


def _plans():
    path = Path(__file__).resolve().parent / "valen_plans.json"
    if not path.is_file():
        pytest.skip("tests/valen_plans.json (official compiler output) not present")
    return json.loads(path.read_text())["cases"]


@pytest.mark.parametrize("name", ["address_change", "mixed_intents", "urgency_score",
                                  "chinese_ticket", "scene_box_and_checks",
                                  "scene_predicate_only"])
def test_submitted_mask_is_official_on_every_valid_row(name):
    plan = _plans()[name]["plan"]
    got, length, pad = executor_mask(plan)
    want, _, _ = official_mask(plan)
    reference = plan["segments"]
    # The two must agree row by row over the whole padded matrix: the official
    # compiler pads its segment ids and its `lengths`, so this is the same shape.
    assert want.shape == (length + pad, length + pad)
    assert np.array_equal(got, want), (
        f"{name}: {int((got != want).sum())} differing positions "
        f"({length} tokens, padded to {length + pad})")


def test_padded_rows_are_harmless():
    # Pad rows carry PADDING and are invalid keys, so they can only see the
    # prefix and the glue -- never a question, and never another pad row. That
    # is what makes padding semantically free: a real row's visible set is
    # unchanged by them.
    plan = _plans()["mixed_intents"]["plan"]
    got, length, pad = executor_mask(plan)
    if pad == 0:
        pytest.skip("this plan needs no padding")
    prefix = plan["prefix"]
    glue = np.array([s == vm.COMMON for s in plan["segments"]])
    expected = np.zeros(length + pad, dtype=bool)
    expected[:prefix] = True
    expected[:length] |= glue
    for row in range(length, length + pad):
        assert np.array_equal(got[row], expected), f"pad row {row} visible set changed"
        assert got[row].any(), f"pad row {row} hides everything (softmax would divide by zero)"
    # And they are not valid keys for anyone else's row.
    assert not got[:length, length:].any(), "a prompt row saw a pad row"


def test_bbox_blocks_collapse_reaches_the_executor_in_the_bbox_case():
    # In `scene_box_and_checks` the bbox question is question 1, so its segment
    # id is 1 -- and `bbox_blocks` collapses the decision questions to 1 as
    # well. The official code therefore puts the bbox question and the decision
    # questions in the *same* block for this particular ordering (verified
    # against `forward_kwargs` directly). Nothing here may "fix" that: matching
    # the reference is the requirement, however surprising the rule looks.
    plan = _plans()["scene_box_and_checks"]["plan"]
    assert plan["bbox_segments"] == [1]
    got, _, _ = executor_mask(plan)
    by_name = {q["qid"]: q for q in plan["questions"]}
    assert got[by_name["has_mug"]["readout"]][by_name["mug"]["readout"]]
    # The isolation the rule promises shows up when the bbox is *not* question
    # 1; `test_valen_mask.py` pins that synthetic case, and this pins that the
    # executor passes the real plan's bbox ids through.
    assert all(q["bbox_segments"] == [1] for q in plan["questions"])


def test_prefix_cannot_see_the_suffix():
    # Prefix rows are bidirectional among themselves and blind to every
    # question; if padding ever leaked into the prefix this would fail.
    for name, case in _plans().items():
        plan = case["plan"]
        got, length, _ = executor_mask(plan)
        prefix = plan["prefix"]
        assert got[:prefix, :prefix].all(), f"{name}: prefix must be bidirectional"
        assert not got[:prefix, prefix:length].any(), f"{name}: prefix saw the suffix"
