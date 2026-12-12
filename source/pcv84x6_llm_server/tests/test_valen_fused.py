import ctypes as c

import numpy as np
import pytest

from app.engine.valen import _tools
from app.engine.valen_fused import FusedValen, prepare_image


class Fake:
    images = 0

    def llm_image_preprocess(self, data, size, limit, patch, merge, temporal,
                             low, high, grid, pixels, error):
        self.images += 1
        assert data == b"jpeg" and size == 4 and limit == 2304
        grid[:] = (1, 2, 4, 8, 1536)
        for i in range(8 * 1536):
            pixels[i] = i
        return 8 * 1536

    def llm_vision_pos_tables(self, t, h, w, grid, positions, indices, weights):
        positions[0], indices[0], weights[0] = 1, 2, 0.25

    def llm_vision_rope(self, ids, n, grids, count, start, pad, merge, result, err):
        assert list(grids) == [1, 2, 4] * 2
        for i in range(len(result)):
            result[i] = i
        return 0

    def cv_fused_decide(self, handle, ids, n, pos, mask, images, count, rows, err):
        assert count == 2 and [im.offset for im in images] == [1, 4]
        assert list(pos[:3*n]) == list(range(3*n))
        assert images[1].pixels[123] == 123 and images[0].indices[0] == 2
        assert images[0].weights[0] == 0.25
        self.mask = np.ctypeslib.as_array(mask, shape=(n, n)).copy()
        rows[0], rows[n*1024-1] = 0x3f80, 0xc000
        return 0


def instance():
    obj = FusedValen.__new__(FusedValen)
    obj.handle, obj.lib = 42, Fake()
    obj.rq, obj.runner, _ = _tools()
    return obj


def test_mixed_media_one_decode_per_image_and_own_mask():
    v = instance()
    media = [prepare_image(v.lib, b"jpeg", 65536, 1638400) for _ in range(2)]
    assert v.lib.images == 2 and media[1]["merged"] == (1, 2)
    plan = dict(input_ids=[42, 248056, 248056, 42, 248056, 248056, 1],
                segments=[0, 0, 0, 0, 1, 1, 2], prefix=3, bbox_segments=[1])
    rows = v.forward(plan, media)
    assert rows.shape == (7, 1024)
    assert rows[0, 0] == 1 and rows[-1, -1] == -2
    np.testing.assert_equal(v.lib.mask, v.runner.visibility(plan["segments"], 3, [1]))


@pytest.mark.parametrize("ids", [[], [42] * 2049, [248320], [-1]])
def test_invalid_request_never_launches(ids):
    with pytest.raises(ValueError):
        instance().forward(dict(input_ids=ids), [])


def test_corrupt_image_is_a_request_error():
    lib = Fake()
    lib.llm_image_preprocess = lambda *args: -1
    with pytest.raises(ValueError, match="image"):
        prepare_image(lib, b"jpeg", 65536, 1638400)



def test_only_the_winning_visual_token_needs_box_regression():
    from app.engine.valen_fused import ground_best

    _, _, vh = _tools()
    rng = np.random.default_rng(621)
    weights = {}
    for name, shape in {
        "decision_norm": (16,), "token_norm": (16,), "query.0": (16, 16),
        "query.2": (8, 16), "key": (8, 16), "gate": (8, 16), "regress.0": (8,),
        "regress.1": (16, 8), "regress.3": (4, 16),
    }.items():
        weights[f"grounding.{name}.weight"] = rng.normal(0, .2, shape).astype("f")
        weights[f"grounding.{name}.bias"] = rng.normal(0, .2, shape[0]).astype("f")
    head = vh.GroundingHead(weights, width=8)
    for grid in ((2, 3), (3, 2), (7, 11), (24, 24)):
        d = rng.normal(size=16).astype("f")
        tokens = rng.normal(size=(grid[0] * grid[1], 16)).astype("f")
        expected = head.decode(*head.forward(d, tokens, grid), grid)
        assert ground_best(head, d, tokens, grid) == expected
