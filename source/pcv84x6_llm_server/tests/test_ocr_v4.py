from pathlib import Path

import numpy as np
import pytest

from app.engine import ocr_ppocr as pp

CONFIG = Path(__file__).resolve().parents[1] / "model-config" / "ppocr_v6"


@pytest.mark.parametrize(("rows", "want"), [
    (1, [(1, 1)]), (3, [(4, 3)]), (9, [(8, 8), (1, 1)]), (20, [(16, 16), (4, 4)]),
    (32, [(16, 16), (16, 16)]),
])
def test_rec_batch_plan_limits_padding(rows, want):
    assert list(pp.rec_batches(rows)) == want


def test_mixed_width_ctc_preserves_original_order_and_ignores_padding(tmp_path, monkeypatch):
    pytest.importorskip("cv2")
    (tmp_path / "ppocrv6-medium-rec.bmodel").touch()
    boxes = [[[i, y] for y in range(4)] for i in (0, 1, 2, 3)]
    crops = [np.full((48, w, 3), v, np.uint8) for w, v in
             ((200, 50), (450, 100), (180, 150), (240, 200))]
    seen = []

    class Recognizer:
        def __init__(self, path, *args):
            assert Path(path).name == "ppocrv6-medium-rec.bmodel"
        def run(self, x):
            seen.append(x.shape)
            if x.shape[0] == 4:
                assert not x[3].any()
            result = np.zeros((x.shape[0], x.shape[-1]//8), np.float32)
            result[:, 0:2] = result[:, 3:4] = np.rint((x[:, 0, 0, :1]*128+127.5)/50)
            return result, np.ones_like(result)*.75

        def close(self):
            pass

    b = pp.OcrBackend.__new__(pp.OcrBackend)
    b._cfg = pp.load_config(CONFIG)
    b._rec_paths = b._find_rec_models(tmp_path)
    b._loaded = []
    b._rec, b._lib_path, b._dev_id = {}, "", 0
    import threading
    b._lock = threading.Lock()
    monkeypatch.setattr(pp, "MultiRec", Recognizer)
    monkeypatch.setattr(pp, "crop_quad", lambda _, box: crops[box[0][0]])
    result = b._read_lines(None, boxes)
    assert [line.text for line in result] == [c*2 for c in b._cfg.labels[1:5]]
    assert [line.width_tier for line in result] == [320, 640, 320, 320]
    assert all(line.score == .75 for line in result)
    assert sorted(seen) == [(1, 3, 48, 640), (4, 3, 48, 320)]


def test_order_breaks_weak_cycle_and_preserves_group():
    from app.engine.ocr_v4 import reading_order
    # 2 -> 0 -> 1 wins over 1 -> 2. Query 3 precedes the component.
    edges = np.zeros((4, 4))
    edges[2, 0], edges[0, 1], edges[1, 2] = 4, 3, .2
    rel = np.zeros_like(edges)
    rel[3, :3], rel[:3, 3] = 7, -7
    assert reading_order([0, 1, 2, 3, 2], rel, edges) == [2, 3, 1, 0, 1]


def test_layout_decodes_offsets_and_preserves_model_order():
    from app.engine.ocr_v4 import regions
    boxes = np.array([[.25, .25, .3, .4, .7, .4, .7, .6, .3, .6],
                      [.5, .75, .1, .4, .9, .4, .9, .6, .1, .6]])
    logits = np.full((2, 25), -12.)
    logits[0, 21], logits[1, 22] = 5, 3
    result = regions(boxes, logits, np.zeros((2, 2)), np.array([[0, 0], [1, 0]]), (100, 200))
    assert [r["label"] for r in result] == ["text", "table"]
    assert result[1]["box"] == [10, 15, 90, 35]
    assert result[1]["quad"][2] == pytest.approx([90, 35])
    assert not regions(boxes, logits-15, np.zeros((2, 2)), np.zeros((2, 2)), (100, 200))


def test_shared_rec_is_a_single_file_for_all_widths(tmp_path):
    b = pp.OcrBackend.__new__(pp.OcrBackend)
    b._cfg = pp.load_config(CONFIG)
    rec = tmp_path / "ppocrv6-medium-rec.bmodel"
    rec.touch()
    assert set(b._find_rec_models(tmp_path).values()) == {rec}


def test_vl_uses_smaller_vision_bucket_without_stretching_text():
    pytest.importorskip("cv2")
    from app.engine.paddle_vl import _patchify
    assert _patchify(np.zeros((60, 320, 3), np.uint8), None)[:2] == (32, 32)
    assert _patchify(np.zeros((650, 800, 3), np.uint8), None)[:2] == (40, 40)
    assert _patchify(np.zeros((1500, 1080, 3), np.uint8), None)[:2] == (56, 56)


def test_doclayout_quad_rectifies_group_before_vl(monkeypatch):
    from app.engine.ocr_vl_page import _group_crop
    quad = [[1, 2], [9, 1], [9, 6], [1, 7]]
    warped = np.ones((5, 8, 3), np.uint8)
    monkeypatch.setattr(pp, "crop_quad", lambda bgr, corners: warped if corners == quad else None)
    src = np.zeros((10, 10, 3), np.uint8)
    assert _group_crop(src, [[1, 1, 9, 7]], None, [{"quad": quad}]) is warped


def test_multi_stage_weights_resident_on_load(tmp_path, monkeypatch):
    import asyncio
    events = []

    class Engine:
        def __init__(self, path, *args):
            self.name = Path(path).stem
            self.input_shapes = [(1, 3, 736, 736)]
            self.num_inputs = 1
            events.append(self.name)

        def close(self):
            events.append("close " + self.name)

    monkeypatch.setattr(pp, "NetEngine", Engine)
    monkeypatch.setattr(pp, "MultiRec", Engine)
    monkeypatch.setattr(pp, "ensure_opencv", lambda: None)
    monkeypatch.setattr(pp, "ensure_pyclipper", lambda: None)
    (tmp_path / "ppocrv6-medium-rec.bmodel").touch()
    backend = pp.OcrBackend(str(tmp_path/"det.bmodel"), str(CONFIG), "ppocrv6-medium", lib_path="lib")
    assert events == ["det", "ppocrv6-medium-rec"]
    assert backend._rec_engine((320, 4)) is backend._rec_engine((1600, 16))
    asyncio.run(backend.close())
    assert events[2:] == ["close ppocrv6-medium-rec", "close det"]


@pytest.mark.parametrize("winner", ["table", "text"])
def test_vl_routes_one_crop_per_v4_table_text_query(winner):
    from app.engine.ocr_v4 import regions

    # The 10152 order sheet scored 0.827 for table and 0.537 for text
    # on one decoder query. A separate text query must still be read.
    boxes = np.array([[.5, .5, .1, .1, .9, .1, .9, .9, .1, .9],
                      [.5, .9, .1, .45, .9, .45, .9, .55, .1, .55]])
    logits = np.full((2, 25), -12.)
    logits[0, 21:23] = [1.56, .148] if winner == "table" else [.148, 1.56]
    logits[1, 22] = 3
    layout = regions(boxes, logits, np.zeros((2, 2)), np.array([[0, 1], [0, 0]]), (100, 200))
    routed = pp._vl_regions(np.zeros((100, 200, 3), np.uint8), layout)
    assert [(r["order"], r["label"]) for r in routed] == [(0, winner), (1, "text")]
