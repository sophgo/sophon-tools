"""Serialized service sessions backed by the compiled Qwen4 volume and BMRuntime."""
import asyncio
from dataclasses import dataclass
from io import BytesIO
import json
import os
from pathlib import Path

from ..base import EngineBackend, Session
from ..prefix_cache import default_max_bytes
from .bmrt import DeviceModel
from .fused4_volume import Fused4Volume
from .layout import expected_networks, fused4_networks, tpu_networks, volume_manifest
from .tokenizer import encode, load_tokenizer
from .tpu_volume import TpuSequence, TpuVolume


async def _run(fn, *args):
    # The synchronous runtime still owns its buffers if the caller disconnects.
    job = asyncio.create_task(asyncio.to_thread(fn, *args))
    try:
        return await asyncio.shield(job)
    except asyncio.CancelledError:
        await job
        raise


@dataclass
class Snapshot:
    tokens: tuple
    position: int
    next_id: int
    trunks: list
    layers: dict
    nbytes: int


class Qwen4Backend(EngineBackend):
    serial_only = True
    supports_chunked_prefill = False
    supports_sampling = False
    supports_vision = True

    def __init__(self, model_path, model_id, lib_path=None, dev_id=0):
        model = Path(model_path)
        manifest = volume_manifest(model)
        if not manifest:
            raise ValueError("Expected a Qwen4 model volume")
        directory = model.parent / "config"
        self.config = json.loads((directory / "config.json").read_text())
        self.preprocess = json.loads((directory / "preprocessor_config.json").read_text())
        generation = json.loads((directory / "generation_config.json").read_text())
        stops = generation["eos_token_id"]
        self.stops = set(stops if isinstance(stops, list) else [stops])
        self.tokenizer = load_tokenizer(directory, self.config["text_config"]["vocab_size"])
        self._model_id = model_id
        self.active = False
        self.fused4 = manifest["indexer"] == "tpu-qsa-fused4"
        self.all_tpu = manifest["indexer"] == "tpu-qsa"
        self.cache_prompt_logits = self.all_tpu or self.fused4
        lib = lib_path or os.getenv("CV84X6_LLM_LIB") or (
            Path(__file__).resolve().parents[3] / "lib/libcv84x6_llm.so")
        if self.fused4:
            self.device = None
            self.volume = Fused4Volume(model, lib, dev_id, self.config, manifest)
            try:
                names = fused4_networks(
                    self.config,
                    ple_layout=manifest.get("ple_layout"),
                    embed_layout=manifest.get("embed_layout"),
                    rope_layout=manifest.get("rope_layout"),
                    batched_prefill=bool(manifest.get("batched_prefill", False)),
                    shift_stage=bool(manifest.get("shift_stage", False)),
                    qsa_kv_gather=bool(manifest.get("qsa_kv_gather", False)),
                    pf_row_gather=bool(manifest.get("pf_row_gather_lens")),
                    expert_mlp_4x=bool(manifest.get("expert_mlp_4x_lens")),
                    expert_mlp_2x=("expert_mlp_2x_lens" in manifest) if manifest.get("batched_prefill") else None,
                )
                if names != self.volume.networks or len(names) != manifest["network_count"]:
                    raise ValueError("Qwen4 fused4 network inventory differs from the compiled layout")
            except BaseException:
                self.volume.close()
                raise
            if getattr(self.volume, "supports_multi_slot", False):
                self.serial_only = False
                self.session_state_bytes = int(getattr(self.volume, "session_state_bytes", 0) or 0)
                self.kv_bytes_per_token = int(getattr(self.volume, "kv_bytes_per_token", 0) or 0)
                self.linear_state_bytes = int(getattr(self.volume, "linear_state_bytes", 0) or 0)
        else:
            self.device = DeviceModel(model, lib, dev_id)
            try:
                if self.all_tpu:
                    names = tpu_networks(self.config, manifest["logits_slab"],
                                         manifest.get("fused_layers", ()), manifest.get("prefill_layers", ()),
                                         manifest.get("prefill_rows", 0))
                else:
                    names = expected_networks(self.config, manifest["tile"], manifest["logits_slab"])
                if names != self.device.networks or len(names) != manifest["network_count"]:
                    raise ValueError("Qwen4 network inventory differs from the compiled layout")
                if self.all_tpu:
                    self.volume = TpuVolume(self.device, self.config, manifest)
                else:
                    import torch
                    from .volume import Qwen4VolumeSession
                    torch.set_num_threads(1)
                    self.volume = Qwen4VolumeSession(model.parent, lambda _: self.device)
            except BaseException:
                self.device.close()
                raise
        self.host_cache_cap = default_max_bytes()

    @property
    def model_id(self):
        return self._model_id

    @property
    def context_length(self):
        return self.volume.capacity

    async def encode(self, text, images=None):
        h, w = self.volume.grid
        merge = self.config["vision_config"]["spatial_merge_size"]
        return encode(self.tokenizer, text, images, self.config["image_token_id"],
                      (h // merge) * (w // merge))

    def snapshot_points(self, tokens):
        """Snapshot after all consecutive leading system messages (>=128 tokens total).

        Qwen4ChatEncoder may emit a leading reasoning-effort system header block
        followed by the caller's system message block. Walking all consecutive
        leading `<|im_start|>system ... <|im_end|>` blocks enables single-turn
        prefix cache hits when different user questions share a long system prompt,
        while avoiding split overhead on short default headers (<128 tokens).
        """
        if not getattr(tokens, "cacheable", True):
            return []
        toks = list(tokens)
        n = len(toks)
        if n < 136 or not hasattr(self.tokenizer, "encode_single_token"):
            return []
        try:
            im_start = self.tokenizer.encode_single_token("<|im_start|>")
            im_end = self.tokenizer.encode_single_token("<|im_end|>")
        except KeyError:
            return []
        sys_toks = self.tokenizer.encode_ordinary("system")
        if not sys_toks:
            return []
        pos = 0
        sys_end = 0
        while pos < n and toks[pos] == im_start:
            role_start = pos + 1
            if toks[role_start : role_start + len(sys_toks)] != sys_toks:
                break
            try:
                end_idx = toks.index(im_end, role_start + len(sys_toks))
            except ValueError:
                return []
            cut = end_idx + 1
            if cut < n and toks[cut] != im_start:
                cut += 1
            sys_end = cut
            pos = cut
        if 128 <= sys_end < n and im_start in toks[sys_end:]:
            return [sys_end]
        return []

    async def new_session(self):
        multi_slot = bool(
            getattr(self, "fused4", False)
            and getattr(getattr(self, "volume", None), "supports_multi_slot", False)
        )
        if multi_slot:
            return Fused4ChatSession(self)
        if self.active:
            raise RuntimeError("Qwen4 volume is in use")
        self.active = True
        try:
            if getattr(self, "fused4", False):
                return Fused4ChatSession(self)
            return TpuChatSession(self) if self.all_tpu else VolumeChatSession(self)
        except BaseException:
            self.active = False
            raise

    async def close(self):
        try:
            self.volume.close()
        finally:
            if self.device is not None:
                self.device.close()


class VolumeChatSession(Session):
    def __init__(self, owner):
        self.owner = owner
        self.volume = v = owner.volume
        self.consumed_tokens = []
        self.next_id = None
        self.pending = None
        v.length = v.position = 0
        for trunk in v.trunks:
            trunk.state, trunk.length, trunk.token_history = {}, 0, ()
        for attn in v.attention.values():
            cache = attn.indexer.cache
            cache.length, cache.tail = 0, None
            # The compiled attention kernels may read masked padding.
            for kind in ("attend", "attend_prefill"):
                if kind in attn.inputs:
                    for port in ("keys", "values"):
                        attn.inputs[kind][port].fill(0)

    @property
    def token_len(self):
        return self.volume.length

    def _append(self, ids):
        from .assets import image_pixels
        images = []
        for blob in getattr(ids, "images", ()):
            pixels = image_pixels(BytesIO(blob), self.owner.config, self.owner.preprocess,
                                  self.volume.grid)
            images.append(self.volume.image(pixels))
        logits = self.volume.append(ids, images)
        self.next_id = int(logits.argmax())
        self.consumed_tokens.extend(ids)

    async def feed_prompt(self, tokens):
        await _run(self._append, tokens)
        self.pending = None

    async def step(self):
        if self.pending is not None:
            await _run(self._append, [self.pending])
        if self.next_id is None:
            raise RuntimeError("Qwen4 decode requires a nonempty prompt")
        self.pending = self.next_id
        return self.next_id

    def is_stop_token(self, token):
        return token in self.owner.stops

    def decode_bytes(self, tokens):
        return b"".join(self.owner.tokenizer.decode_single_token_bytes(i)
                        for i in tokens if not self.is_stop_token(i))

    def decode(self, tokens):
        return self.decode_bytes(tokens).decode("utf-8", errors="replace")

    async def snapshot(self, token_len):
        if self.next_id is None or token_len != self.token_len:
            raise ValueError("Qwen4 snapshots require the exact consumed prefix")
        trunks, layers, size = [], {}, 0
        # Capturing a short prefix still retains full GDN recurrent states.
        # Check the host budget before copying the large KV arrays.
        for attn in self.volume.attention.values():
            cache = attn.indexer.cache
            size += sum(attn.inputs["attend"][key][:token_len].nbytes for key in ("keys", "values"))
            size += cache.keys[:, :cache.completed].numel() * cache.keys.element_size()
            if cache.tail is not None:
                size += cache.tail.numel() * cache.tail.element_size()
        for trunk in self.volume.trunks:
            # append_tokens replaces each layer's arrays, never mutates them.
            state = trunk.state.copy()
            trunks.append((state, trunk.token_history))
            size += sum(a.nbytes for ports in state.values() for a in ports.values())
        if size > self.owner.host_cache_cap:
            raise ValueError("Qwen4 snapshot exceeds the host cache budget")
        for layer, attn in self.volume.attention.items():
            cache = attn.indexer.cache
            compressed = cache.keys[:, :cache.completed].clone()
            kv = [attn.inputs["attend"][key][:token_len].copy() for key in ("keys", "values")]
            layers[layer] = (kv, compressed, cache.tail)
        return Snapshot(tuple(self.consumed_tokens), self.volume.position, self.next_id,
                        trunks, layers, size)

    async def restore(self, snap):
        length = len(snap.tokens)
        self.volume.length, self.volume.position = length, snap.position
        self.next_id, self.pending = snap.next_id, None
        self.consumed_tokens = list(snap.tokens)
        for trunk, (state, history) in zip(self.volume.trunks, snap.trunks):
            trunk.state, trunk.length, trunk.token_history = state.copy(), length, history
        for layer, (kv, compressed, tail) in snap.layers.items():
            attn = self.volume.attention[layer]
            cache = attn.indexer.cache
            cache.length, cache.tail = length, tail
            cache.keys[:, :cache.completed].copy_(compressed)
            for kind in ("attend", "attend_prefill"):
                if kind in attn.inputs:
                    for key, value in zip(("keys", "values"), kv):
                        attn.inputs[kind][key][:length] = value

    async def close(self):
        self.owner.active = False


@dataclass
class TpuSnapshot:
    tokens: tuple
    next_id: int
    state: tuple
    nbytes: int


class TpuChatSession(VolumeChatSession):
    def __init__(self, owner):
        self.owner = owner
        self._closed = False
        self.volume = TpuSequence(owner.volume)
        self.consumed_tokens = []
        self.next_id = self.pending = None

    def _append(self, ids):
        from .tpu_volume import image_patches
        images = [self.owner.volume.image(image_patches(BytesIO(blob), self.owner.config,
                                                        self.owner.volume.grid))
                  for blob in getattr(ids, "images", ())]
        self.next_id = self.volume.append(ids, images)
        self.consumed_tokens.extend(ids)

    async def snapshot(self, token_len):
        if self.next_id is None or token_len != self.token_len:
            raise ValueError("Qwen4 snapshots require the exact consumed prefix")
        state, size = self.volume.snapshot(self.owner.host_cache_cap)
        return TpuSnapshot(tuple(self.consumed_tokens), self.next_id, state, size)

    async def restore(self, snap):
        self.volume.restore(snap.state)
        self.consumed_tokens = list(snap.tokens)
        self.next_id, self.pending = snap.next_id, None

    async def close(self):
        if self._closed:
            return
        self.volume.close()
        self._closed = True
        await super().close()


class Fused4ChatSession(VolumeChatSession):
    def __init__(self, owner):
        self.owner = owner
        self._closed = False
        self.volume = owner.volume
        self._multi_slot = bool(getattr(self.volume, "supports_multi_slot", False))
        if self._multi_slot:
            self._slot_id = self.volume.create_session()
        else:
            self._slot_id = None
            self.volume.reset()
        self.consumed_tokens = []
        self.next_id = self.pending = None

    @property
    def token_len(self):
        if self._multi_slot:
            return 0 if self._closed else self.volume.slot_length(self._slot_id)
        return self.volume.length

    def _append(self, ids):
        raw_images = getattr(ids, "images", ())
        if raw_images:
            from .tpu_volume import image_patches
            images = [self.volume.image(image_patches(BytesIO(blob), self.owner.config,
                                                      self.volume.grid))
                      for blob in raw_images]
        else:
            images = ()
        if self._multi_slot:
            self.next_id = self.volume.append_slot(self._slot_id, ids, images)
        else:
            self.next_id = self.volume.append(ids, images)
        self.consumed_tokens.extend(ids)

    async def snapshot(self, token_len):
        if self.next_id is None or token_len != self.token_len:
            raise ValueError("Qwen4 snapshots require the exact consumed prefix")
        if self._multi_slot:
            blob, size = await _run(self.volume.snapshot_slot, self._slot_id, self.owner.host_cache_cap)
        else:
            blob, size = self.volume.snapshot(self.owner.host_cache_cap)
        return TpuSnapshot(tuple(self.consumed_tokens), self.next_id, blob, size)

    async def restore(self, snap):
        if self._multi_slot:
            await _run(self.volume.restore_slot, self._slot_id, snap.state)
        else:
            self.volume.restore(snap.state)
        self.consumed_tokens = list(snap.tokens)
        self.next_id, self.pending = snap.next_id, None

    async def close(self):
        if self._closed:
            return
        self._closed = True
        if self._multi_slot:
            self.volume.destroy_session(self._slot_id)
        else:
            await super().close()
