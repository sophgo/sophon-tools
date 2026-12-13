"""Replay the 10152 layout results with the original page pixels."""
from pathlib import Path

import numpy as np
from PIL import Image
import pytest

from app.engine.ocr_ppocr import OcrBackend
from app.engine.ocr_vl_page import recognise_page, run_vl_page


@pytest.mark.parametrize("name,answer", [
    ("text", "Hello World\nOrder 12345"),
    ("formula", "x+2=10"),
    ("blank", ""),
])
async def test_sparse_vl_covers_missed_ink(monkeypatch, name, answer):
    if name == "blank":
        image = np.full((240, 560, 3), 255, dtype=np.uint8)
    else:
        path = Path(__file__).parent / "data" / "ocr" / f"sparse_{name}.png"
        image = np.asarray(Image.open(path))[:, :, ::-1]
    layout = []
    if name == "text":
        layout = [dict(label="text", score=.610453, box=[55, 124, 276, 158],
                       quad=[[55, 124], [276, 124], [276, 158], [55, 158]])]
    backend = object.__new__(OcrBackend)
    monkeypatch.setattr(backend, "_decode", lambda raw: image)
    monkeypatch.setattr(backend, "layout_regions", lambda *args: (layout, 53.62))

    class Workers:
        async def detect_page(self, rid, raw):
            return backend._detect_page_sync(raw)

        async def ocr_page(self, rid, raw, regions):
            async def read(crop, task):
                assert task == "OCR:"
                assert np.array_equal(crop, image)
                return {"text": answer, "tokens": 8}

            page = await recognise_page(image, regions, recognise=read, page_hw=image.shape[:2])
            return {"text": page.markdown, "blocks": page.blocks}

    workers = Workers()
    result = await run_vl_page(workers, workers, "image", "req")
    assert result["text"].split() == answer.split()
    assert [b["box"] for b in result["blocks"]] == ([[0, 0, 560, 240]] if answer else [])


async def test_empty_whole_page_ocr_retries_as_formula(monkeypatch):
    backend = object.__new__(OcrBackend)
    image = np.asarray(Image.open(Path(__file__).parent / "data/ocr/sparse_formula.png"))
    monkeypatch.setattr(backend, "_decode", lambda raw: image)
    monkeypatch.setattr(backend, "layout_regions", lambda *args: ([], 10))
    regions = backend._detect_page_sync(b"")["regions"]

    async def read(crop, task):
        if task == "Formula Recognition:":
            return {"text": r"\[x+2=10\]", "tokens": 8, "timings": {"decode_ms": 8}}
        return {"text": "", "tokens": 1, "timings": {"decode_ms": 2}}

    page = await recognise_page(image, regions, recognise=read, page_hw=image.shape[:2])
    assert "x+2=10" in page.markdown
    assert page.blocks[0]["task"] == "Formula Recognition:"
    assert page.vl_tokens == 9 and page.vl_ms == 10


@pytest.mark.parametrize("label", ["table", "image", "display_formula"])
def test_sparse_specialized_region_keeps_v4_geometry(monkeypatch, label):
    backend = object.__new__(OcrBackend)
    image = np.asarray(Image.open(Path(__file__).parent / "data/ocr/sparse_text.png"))
    quad = [[55, 124], [276, 124], [276, 158], [55, 158]]
    region = dict(label=label, score=.9, box=[55, 124, 276, 158], quad=quad, order=1)
    monkeypatch.setattr(backend, "_decode", lambda raw: image)
    monkeypatch.setattr(backend, "layout_regions", lambda *args: ([region], 10))
    out, = backend._detect_page_sync(b"")["regions"]
    assert out["label"] == label and out["quad"] == quad and out["order"] == 1
