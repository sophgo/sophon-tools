import ctypes as c

import pytest

from app.engine.aux_native import AuxNativeError
from app.engine.embed_fused import BatchEngine


class Library:
    def __init__(self):
        self.calls = []

    def cv_fused_embed(self, handle, rows, lengths, count, dim, out, error):
        self.calls.append([[rows[i][j] for j in range(lengths[i])] for i in range(count)])
        for i in range(count):
            out[i * dim], out[i * dim + 1] = rows[i][0], rows[i][lengths[i] - 1]
        return 0

    def cv_fused_close(self, handle):
        self.calls.append("closed")


def engine():
    instance = BatchEngine.__new__(BatchEngine)
    instance.lib = Library()
    instance.handle = 123
    return instance


def test_batch_passes_ragged_rows_once_and_normalizes_after_truncation():
    e = engine()
    result = e.forward_batch([[3, 7, 4], [0, 1]], 2)
    assert e.lib.calls == [[[3, 7, 4], [0, 1]]]
    assert result[0] == pytest.approx([0.6, 0.8])
    assert result[1] == [0.0, 1.0]
    assert e.forward([3, 4], 2) == pytest.approx(result[0])
    e.close()
    e.close()
    assert e.lib.calls.count("closed") == 1
    with pytest.raises(AuxNativeError):
        e.forward([1])


@pytest.mark.parametrize("rows,dim", [([[]], 2), ([[1], [0] * 2049], 4), ([[0]], 0),
                                      ([[0]], 1025), ([[1 << 32]], 2)])
def test_batch_rejects_invalid_input_before_launch(rows, dim):
    e = engine()
    with pytest.raises(AuxNativeError):
        e.forward_batch(rows, dim)
    assert not e.lib.calls


def test_batch_propagates_failure():
    e = engine()

    def fail(*args):
        c.cast(args[-1], c.POINTER(c.c_char_p))[0] = b"bad launch"
        return -1

    e.lib.cv_fused_embed = fail
    with pytest.raises(AuxNativeError, match="bad launch"):
        e.forward_batch([[1]], 2)



def test_worker_dispatches_one_validated_batch_without_reordering():
    from app.engine.aux_backend import AuxEmbedBackend
    worker = AuxEmbedBackend.__new__(AuxEmbedBackend)
    worker._engine = engine()
    assert worker._forward_all([[3, 4], [0, 1]], 2)[1] == [0, 1]
    assert worker._engine.lib.calls == [[[3, 4], [0, 1]]]


def test_graph_detection_uses_bounded_metadata_not_filename_or_weights(tmp_path):
    import struct
    from app.engine.embed_fused import has_graph
    path = tmp_path / "legacy.bmodel"
    marker = b"\x0c\0\0\0embed_tokens\0"
    header = struct.pack("<III", 0xff55aaee, 64, len(marker)) + bytes(52)
    path.write_bytes(header + bytes(len(marker)) + marker)
    assert not has_graph(path, "embed_tokens")
    path.write_bytes(header + marker)
    assert has_graph(path, "embed_tokens")
    assert not has_graph(path, "valen_tokens")
    path.write_bytes(header[:8])
    assert not has_graph(path, "embed_tokens")
