"""Build the additive attention mask a Valen request needs for the NPU prefill.

The bmodel's full-attention blocks take `attention_mask [1, 1, L, L]` as an
additive bf16 matrix (0 = visible, large negative = hidden). Valen's own mask is
boolean and lives in `block_attention.py`; this module reproduces it exactly, in
the form the bmodel expects.

Reproduced from the official pipeline, in two steps:

1. ``forward_kwargs(mask="bbox_blocks", ...)`` rewrites the segment ids: every
   suffix token whose segment is a *decision* question is collapsed into segment
   1, so all decision questions share one block, while each ``bbox`` question
   keeps its own id and stays isolated. (Tokens whose segment is the glue,
   ``COMMON == 0``, are left alone.)

2. ``segment_mask()`` then applies, per row:

   * prefix rows (``seg < 0``): see prefix keys only, in **both** directions;
   * suffix rows: see every prefix key, the glue, and their **own** segment id;
   * padded rows keep one visible key so the softmax stays finite.

Step 1 is what makes ``mixed_intents`` differ from a naive per-question mask: its
three decision questions are one block, not three.
"""

import numpy as np

NEGATIVE = -1.0e9
COMMON = 0
PADDING = -2


def collapse_bbox_blocks(segments, bbox_segments):
    """Apply forward_kwargs' bbox_blocks rewrite to one row's segment ids."""
    segs = np.asarray(segments, dtype=np.int64).copy()
    bbox = np.asarray(sorted(set(bbox_segments or ())), dtype=np.int64)
    # `suffix = segments > COMMON`, i.e. question blocks only (glue is 0).
    suffix = segs > COMMON
    if bbox.size:
        keep = np.isin(segs, bbox)
    else:
        keep = np.zeros_like(suffix)
    collapse = suffix & ~keep
    segs[collapse] = 1
    return segs


def segment_mask(segments, prefix_length, valid=None):
    """Boolean [L, L] visibility for one row, mirroring block_attention."""
    segs = np.asarray(segments, dtype=np.int64)
    length = len(segs)
    order = np.arange(length)
    if valid is not None:
        valid = np.asarray(valid, dtype=bool)
    else:
        valid = np.ones(length, dtype=bool)

    query_prefix = order[:, None] < prefix_length
    key_prefix = order[None, :] < prefix_length
    valid_key = valid[None, :]

    suffix_rule = key_prefix | (segs[None, :] == COMMON) | (segs[None, :] == segs[:, None])
    visible = np.where(query_prefix, key_prefix, suffix_rule)
    visible = visible & valid_key
    # A row that hides everything would make the softmax divide by zero. The
    # official rule is `visible[:, :, 0] |= ~visible.any(-1)` -- it keeps
    # *key column 0* for every empty query row. Writing row 0 instead (which is
    # what a plain `visible[0] |= ...` does) silently widens the first query
    # row and leaves the padded rows empty, so it must be the column.
    visible[:, 0] |= ~visible.any(-1)
    return visible


def additive_mask(segments, prefix_length, bbox_segments=(), valid=None):
    """[1, 1, L, L] additive mask exactly as the official bbox_blocks produces."""
    segs = collapse_bbox_blocks(segments, bbox_segments)
    visible = segment_mask(segs, prefix_length, valid)
    return np.where(visible, 0.0, NEGATIVE).astype(np.float32)[None, None, :, :]


def valen_segments(base_length, question_blocks, total_length=None):
    """Segment ids for a compiled shared-state row (raw, before bbox collapsing)."""
    suffix = total_length if total_length is not None else base_length + sum(question_blocks)
    segments = np.full(suffix, -1, dtype=np.int64)
    cursor = base_length
    for index, size in enumerate(question_blocks, start=1):
        segments[cursor:cursor + size] = index
        cursor += size
    if cursor < suffix:
        segments[cursor:] = 0     # trailing glue / readouts
    return segments


if __name__ == "__main__":
    # Prefix bilateral, questions isolated from each other.
    segs = np.array([-1, -1, -1, 1, 1, 0, 2])
    visible = segment_mask(segs, 3)
    assert visible[0, 1] and visible[1, 0], "prefix must be bidirectional"
    assert not visible[0, 3], "prefix must not see the question suffix"
    assert visible[3, 0] and visible[3, 4], "question sees prefix and itself"
    assert not visible[3, 6], "questions must not see each other"

    # bbox_blocks rewrite, checked against the official forward_kwargs:
    # with no bbox question every decision block collapses into segment 1,
    segs = np.array([-1, -1, 0, 1, 1, 2, 2])
    assert list(collapse_bbox_blocks(segs, ())) == [-1, -1, 0, 1, 1, 1, 1]
    # and with segment 2 declared bbox it keeps its own id.
    assert list(collapse_bbox_blocks(segs, (2,))) == [-1, -1, 0, 1, 1, 2, 2]

    visible = segment_mask(collapse_bbox_blocks(segs, ()), 2)
    assert visible[3, 5], "decision questions share one block"
    visible = segment_mask(collapse_bbox_blocks(segs, (2,)), 2)
    assert visible[3, 4] and not visible[3, 5], "bbox block stays isolated"

    mask = additive_mask(segs, 2)
    assert mask.shape == (1, 1, 7, 7)
    assert mask[0, 0, 0, 2] == NEGATIVE and mask[0, 0, 0, 1] == 0.0
    print("mask semantics OK")
