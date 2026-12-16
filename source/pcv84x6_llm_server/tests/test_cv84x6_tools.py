"""The SSE probes share a protocol while keeping their per-model defaults."""
import hashlib
import io
import json
import sys
from unittest.mock import Mock

import pytest

from tools import cv84x6_sse as sse


@pytest.mark.parametrize("name,limit", [("qwen4", None), ("qwen36", 25200)])
def test_probe_defaults_and_placement(tmp_path, monkeypatch, name, limit):
    from importlib import import_module

    probe = import_module(f"tools.{name}.http_sse")
    out = tmp_path / "run.json"
    monkeypatch.chdir(tmp_path)
    monkeypatch.setattr(sys, "argv", [name, "model", str(out), "--core-list", "2,3"])
    read = Mock(return_value={"used": 0})
    run = Mock()
    monkeypatch.setattr(probe, "ion", read)
    monkeypatch.setattr(sse, "mailbox", lambda: [0] * 4)
    monkeypatch.setattr(sse, "run", run)
    probe.main()
    args, root, _, model, metric = run.call_args.args
    assert args.core_list == (2, 3)
    assert args.mem_limit_mb == limit
    assert model == probe.MODEL
    assert metric is read
    assert not root.exists()
    assert json.loads(out.read_text())["after"]["used"] == 0


def test_stream_preserves_model_usage_and_content_hash(monkeypatch):
    def serve(request, timeout):
        payload = json.loads(request.data)
        assert payload["model"] == "isolated"
        assert payload["stream_options"]["include_usage"]
        return io.BytesIO(
            b'data: {"choices":[{"delta":{"content":"abc"}}]}\n'
            b'data: {"choices":[{"delta":{"content":"d"},"finish_reason":"length"}]}\n'
            b'data: {"choices":[],"usage":{"completion_tokens":3}}\n'
            b'data: [DONE]\n'
        )

    monkeypatch.setattr(sse, "urlopen", serve)
    result = sse.measure("http://localhost", "", 2, 3, False, "isolated", lambda: {"used": 17})
    assert len(result["rows"]) == 2
    assert result["ion"]["used"] == 17
    for row in result["rows"]:
        assert row["usage"]["completion_tokens"] == 3
        assert len(row["times"]) == 2
        assert row["sha256"] == hashlib.sha256(b"abcd").hexdigest()
