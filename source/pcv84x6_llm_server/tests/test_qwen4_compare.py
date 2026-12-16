"""Qwen4 board evidence must fail closed on mismatches or incomplete captures."""

import json
from copy import deepcopy

import numpy as np
import pytest

from tools.qwen4.compare import benchmark, compare, metrics


def pair(tmp_path, data, filename):
    before, after = tmp_path / "a", tmp_path / "b"
    for d in (before, after):
        d.mkdir()
        (d / filename).write_text(json.dumps(data))
    return before, after


def test_bench_requires_every_step_and_lane(tmp_path):
    row = {
        "batch": 2,
        "lengths": [64, 80],
        "prefill": [{"tps": 100}, {"tps": 90}],
        "steps": 1,
        "warmup_ns": [500],
        "tokens": [[1, 2], [3, 4], [5, 6]],
        "logits": [{"sha256": "one"}, {"sha256": "two"}],
        "tps": 50,
    }
    data = {
        "trace": None,
        "ion_after": {"used": 0},
        "text_sha256": "same",
        "cases": {"mixed": row},
    }
    a, b = pair(tmp_path, data, "bench.json")
    assert benchmark(a, b)["mixed"]["token_ids"] == 6
    for field, value in (("logits", []), ("tokens", [[1, 2]]), ("lengths", [64, 64])):
        bad = deepcopy(data)
        bad["cases"]["mixed"][field] = value
        (b / "bench.json").write_text(json.dumps(bad))
        with pytest.raises(ValueError, match="mismatch"):
            benchmark(a, b)
    for d in (a, b):
        data["cases"]["mixed"]["tokens"][-1] = [5]
        (d / "bench.json").write_text(json.dumps(data))
    with pytest.raises(ValueError, match="incomplete"):
        benchmark(a, b)
    data["trace"] = "async"
    (b / "bench.json").write_text(json.dumps(data))
    with pytest.raises(ValueError, match="uninstrumented"):
        benchmark(a, b)


def test_raw_bits_and_restored_state_are_independent_gates(tmp_path):
    data = {
        "ion_after": {"used": 0},
        "batch": {"b2": {"lengths": [1, 1], "checks": [[1], [2]]}},
        "snapshots": {"2051": {"snapshot_sha256": "same", "checks": [42]}},
        "archive": {"4104": 4},
        "vision": {"red": 31},
        "ref": [11],
    }
    a, b = pair(tmp_path, data, "verify.json")
    np.save(a / "logits.npy", np.array([0.0], dtype=np.float32))
    np.save(b / "logits.npy", np.array([-0.0], dtype=np.float32))
    with pytest.raises(ValueError, match="raw logits differ"):
        compare(a, b, None)
    for field in ("archive", "snapshots", "batch"):
        bad = deepcopy(data)
        bad[field] = {}
        (b / "verify.json").write_text(json.dumps(bad))
        with pytest.raises(ValueError, match="mismatch"):
            compare(a, b, None)
    data["snapshots"]["2051"]["snapshot_sha256"] = "other"
    (b / "verify.json").write_text(json.dumps(data))
    with pytest.raises(ValueError, match="snapshot bytes"):
        compare(a, b, None)


def test_fp32_metrics_handle_ties_and_reject_nonfinite():
    row = np.zeros(248320, dtype=np.float32)
    row[:2] = 1
    ref = np.broadcast_to(row, (32, row.size))
    other = row.copy()
    other[1] = 2
    board = np.broadcast_to(other, ref.shape)
    result = metrics(ref, board)
    assert result["positions"][0]["reference"] == [0, 1, 2, 3, 4]
    avg = result["mean"]
    assert 0 < avg["cos"] < 1 and avg["kl"] > 0
    assert avg["top1"] == 0 and avg["top5"] == 1 and avg["overlap"] == 1
    other[-1] = np.nan
    with pytest.raises(ValueError, match="non-finite"):
        metrics(ref, board)
