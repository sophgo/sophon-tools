import pytest

from app.core.downloader import _known_magic_ok
from app.engine.minicpmv47 import layout as mc
from app.engine.qwen35 import layout as q35
from app.engine.qwen36 import layout as q36
from app.engine.qwen38 import layout as q38
from app.engine.qwen4 import layout as q4


@pytest.mark.parametrize("layout", [q35, q36, q38, mc, q4])
def test_external_paths_prefer_bf16_and_honor_exact_manifest(layout, tmp_path):
    manifest = {"embed_layout": "cpu_bf16"}
    old = tmp_path / "embed_w8.bin"
    old.touch()
    extra = [tmp_path / "mtp_norm.bin"] if layout is q38 else []
    assert layout.external_weight_files(manifest, tmp_path) == [old, *extra]
    new = tmp_path / "embed_bf16.bin"
    new.touch()
    assert layout.external_weight_files(manifest, tmp_path) == [new, *extra]
    manifest["embed_file"] = "custom.bin"
    assert layout.external_weight_files(manifest, tmp_path) == [tmp_path / "custom.bin", *extra]
    for bad in ("../escape", "a\\b", "a\0b", ".", "", 42):
        with pytest.raises(ValueError):
            layout.external_weight_files(dict(manifest, embed_file=bad), tmp_path)


@pytest.mark.parametrize("name,magic", [("embed", b"EMBF"), ("ple", b"PLEB")])
def test_bf16_magic(name, magic):
    file = f"volume/{name}_bf16.bin"
    assert _known_magic_ok(file, magic, None)
    assert not _known_magic_ok(file, b"EMW8", None)


@pytest.mark.parametrize("layout,env", [(q35, "CV_Q35F_EMBED_MEM"), (q36, "CV_Q36M_EMBED_MEM")])
def test_bf16_mmap_default(layout, env, monkeypatch, tmp_path):
    m = {"embed_layout": "cpu_bf16", "embed_file": "embed_bf16.bin"}
    monkeypatch.delenv(env, raising=False)
    assert layout.effective_embed_mem_mode(m, tmp_path, 64 << 30) == "mmap"
    monkeypatch.setenv(env, "host")
    assert layout.effective_embed_mem_mode(m, tmp_path) == "host"


def test_q4_native_inventory_and_placement(monkeypatch, tmp_path):
    cfg = {"text_config": {"layer_types": []}, "vision_config": {"depth": 0}}
    m = {"ple_layout": "cpu_bf16", "embed_layout": "cpu_bf16"}
    assert q4.fused4_networks(cfg, **m) == q4.fused4_networks(cfg, "cpu_w4", embed_layout="cpu_w8")
    monkeypatch.delenv("CV_Q4F_PLE_MEM", raising=False)
    assert q4.effective_ple_mem_mode(m, tmp_path) == "emmc_mmap"
    (tmp_path / "ple_w4.bin").touch()
    assert q4.effective_ple_mem_mode(m, tmp_path) == "emmc_direct"
    for name in ("ple_bf16.bin", "embed_bf16.bin"):
        (tmp_path / name).touch()
    assert q4.effective_ple_mem_mode(m, tmp_path) == "emmc_mmap"
    assert [p.name for p in q4.external_weight_files(m, tmp_path)] == ["ple_bf16.bin", "embed_bf16.bin"]
