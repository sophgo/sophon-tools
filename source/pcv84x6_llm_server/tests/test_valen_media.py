"""The request entry point must take each request's own media.

The reviewer drove `--request` and got `images=0` for a picture-only predicate
request, and a bbox question crashed because its grid was `None`. The cause was
one global `--image` standing in for every request's media. These tests pin the
compiler half of the fix: a request's pad count and a bbox question's grid come
from that request's own image, and a request the port cannot serve fails with a
sentence instead of a traceback.
"""

from __future__ import annotations

import json
import sys
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parent.parent
TOOLS = ROOT / "tools" / "valen"
sys.path.insert(0, str(TOOLS))

import request as rq  # noqa: E402

ASSETS = Path(__file__).resolve().parent / "valen_assets"


def _tokenizer():
    import os
    candidate = os.environ.get("VALEN_TOKENIZER_DIR")
    if candidate and (Path(candidate) / "tokenizer.json").is_file():
        return rq.load_tokenizer(str(candidate))
    for directory in (ROOT / "model-config" / "qwen3_5",
                      Path("/opt/sophgo/cv84x6_llm_server/model-config/qwen3_5")):
        if (directory / "tokenizer.json").is_file():
            return rq.load_tokenizer(str(directory))
    pytest.skip("no tokenizer.json; set VALEN_TOKENIZER_DIR to run this check")


def _picture(text=""):
    content = [{"type": "input_text", "text": text}] if text else []
    content.append({"type": "input_image", "image_url": "scene.png"})
    return {"input": [{"role": "user", "content": content}],
            "questions": [{"name": "has_mug", "type": "predicate",
                           "instructions": "Is there a mug?"}]}


def _with_bbox():
    return {"input": [{"role": "user",
                       "content": [{"type": "input_image", "image_url": "scene.png"}]}],
            "questions": [{"name": "mug", "type": "bbox",
                           "instructions": "The red mug.", "image": 0},
                          {"name": "has_mug", "type": "predicate",
                           "instructions": "Is there a mug?"}]}


def test_media_supplies_the_pad_count_and_the_bbox_grid():
    tokenizer = _tokenizer()
    media = [{"pad": 576, "merged": (24, 24), "grid": (1, 48, 48), "patches": 2304}]
    plan = rq.compile_request(tokenizer, _with_bbox(), media)
    # 576 pad rows + two vision tokens + the template's own tokens.
    assert plan["has_image"]
    box = plan["questions"][0]
    assert box["image_grid"] == (24, 24), "the bbox grid must be the merged grid"
    assert len(box["image_positions"]) == 576
    assert box["image_positions"][0] == 4
    # A picture with 576 pad rows is 576 tokens longer than the same text alone.
    text_only = rq.compile_request(tokenizer, {"input": "x", "questions": [
        {"name": "q", "type": "predicate", "instructions": "Is it?"}]})
    assert plan["length"] - text_only["length"] > 576


def test_a_different_image_gets_a_different_pad_count():
    # The bug was one global image standing in for all requests. Geometry is
    # per image: a 1024-patch picture must not be compiled with 576 pads.
    tokenizer = _tokenizer()
    small = [{"pad": 256, "merged": (16, 16), "grid": (1, 32, 32), "patches": 1024}]
    plan = rq.compile_request(tokenizer, _picture(), small)
    assert plan["length"] < rq.compile_request(tokenizer, _picture(),
                                               [{"pad": 576, "merged": (24, 24),
                                                 "grid": (1, 48, 48), "patches": 2304}])["length"]


def test_media_count_must_match_the_request():
    tokenizer = _tokenizer()
    with pytest.raises(ValueError, match="image"):
        rq.compile_request(tokenizer, _picture(), [])


def test_a_second_image_is_indexed_by_the_question():
    tokenizer = _tokenizer()
    two = {"input": [{"role": "user", "content": [
        {"type": "input_image", "image_url": "a.png"},
        {"type": "input_image", "image_url": "b.png"}]}],
        "questions": [{"name": "first", "type": "bbox", "instructions": "A.", "image": 0},
                      {"name": "second", "type": "bbox", "instructions": "B.", "image": 1}]}
    media = [{"pad": 4, "merged": (2, 2), "grid": (1, 4, 4), "patches": 16},
             {"pad": 9, "merged": (3, 3), "grid": (1, 6, 6), "patches": 36}]
    plan = rq.compile_request(tokenizer, two, media)
    first, second = plan["questions"]
    assert first["image_grid"] == (2, 2)
    assert second["image_grid"] == (3, 3)
    assert len(first["image_positions"]) == 4
    assert len(second["image_positions"]) == 9
    assert max(first["image_positions"]) < min(second["image_positions"])


def test_unsupported_media_is_rejected_clearly():
    # `resolve_media` is the entry point's guard; importing it must not need a
    # board, but it does import the runner, which needs numpy only.
    import run_valen as rv

    with pytest.raises(ValueError, match="video"):
        rv.resolve_media({"input": [{"role": "user", "content": [
            {"type": "input_video", "video_url": "clip.mp4"}]}]}, ".")
    with pytest.raises(ValueError, match="remote media"):
        rv.resolve_media({"input": [{"role": "user", "content": [
            {"type": "input_image", "image_url": "https://example.com/a.png"}]}]}, ".")
    with pytest.raises(ValueError, match="media not found"):
        rv.resolve_media(_picture(), "/nonexistent-root")


def test_text_only_requests_have_no_media():
    import run_valen as rv

    request = {"input": "Please send my order to my new address.",
               "questions": [{"name": "q", "type": "predicate", "instructions": "Is it?"}]}
    assert rv.resolve_media(request, ".") == []
