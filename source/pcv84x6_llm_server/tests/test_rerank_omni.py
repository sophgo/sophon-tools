"""Tokenizer and request-level contracts for retrieval on CV84X6."""
from pathlib import Path

import pytest

from app.engine import aux_backend as ab
from app.engine.vl_embed_native import render_prompt

ROOT = Path(__file__).resolve().parents[1] / "model-config"


def test_omni_has_one_user_turn_and_no_newline_after_media():
    image = "<|vision_start|><|image_pad|><|image_pad|><|vision_end|>"
    assert render_prompt("caption", 2, "Find", "wemm_embedding_omni") == (
        "<|im_start|>user\nFind\n" + image + "caption<|im_end|>\n")
    assert render_prompt("test", 0, "Retrieve", "wemm_embedding_omni") == (
        "<|im_start|>user\nRetrieve\ntest<|im_end|>\n")


def test_official_rerank_prompt():
    from app.engine.rerank_qwen3 import PairTokenizer
    tok = PairTokenizer(ROOT / "qwen3_embedding")
    # AutoTokenizer from Qwen/Qwen3-Reranker-0.6B e61197ed, no padding.
    assert tok.encode("day", "test") == [
        151644, 8948, 198, 60256, 3425, 279, 11789, 20027, 279, 8502, 3118, 389, 279,
        11361, 323, 279, 758, 1235, 3897, 13, 7036, 429, 279, 4226, 646, 1172, 387,
        330, 9693, 1, 476, 330, 2152, 3263, 151645, 198, 151644, 872, 198, 27, 641,
        1235, 26818, 16246, 264, 3482, 2711, 3239, 11, 17179, 9760, 46769, 429, 4226,
        279, 3239, 198, 27, 2859, 26818, 1899, 198, 75692, 26818, 1273, 151645, 198,
        151644, 77091, 198, 151667, 271, 151668, 271]
    with pytest.raises(ValueError):
        PairTokenizer(ROOT / "bge_reranker_v2_m3")


@pytest.mark.asyncio
async def test_batch_keeps_order_counts_and_rejects_overflow_before_launch():
    from app.engine.rerank_qwen3 import PairTokenizer

    class Device:
        def forward_batch(self, rows):
            assert len(rows) == 2
            return [-2., 3.]

    backend = object.__new__(ab.AuxRerankBackend)
    backend._engine = Device()
    backend._tok = PairTokenizer(ROOT / "qwen3_embedding")
    backend._gate = ab._Serialised(2)
    backend.seq_len = 128
    scores, counts = await backend.rerank("day", ["test", "test test"])
    assert scores == [-2., 3.]
    assert counts == [74, 75]
    with pytest.raises(ab.AuxRequestError):
        await backend.rerank("day", ["test", "x " * 150])


def test_omni_processor_trims_the_caption_separately():
    assert render_prompt("  caption  ", 1, "Find", "wemm_embedding_omni") == (
        "<|im_start|>user\nFind\n<|vision_start|><|image_pad|><|vision_end|>caption<|im_end|>\n")
    assert render_prompt("  test  ", 0, "  foo  ", "wemm_embedding_omni") == (
        "<|im_start|>user\nfoo  \n  test<|im_end|>\n")
