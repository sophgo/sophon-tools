"""Host scheduling and KV storage for the self-contained CV84X6 TPU model."""
from copy import deepcopy
import os
import weakref

import numpy as np


class TpuVolume:

    def __init__(self, model, config, manifest):
        self.model = model
        self.config = config
        self.text = config["text_config"]
        self.capacity = manifest["capacity"]
        self.grid = tuple(manifest["grid"])
        self.slab = manifest["logits_slab"]
        self.fused_layers = set(manifest.get("fused_layers", ()))
        self.prefill_layers = (set(manifest.get("prefill_layers", ()))
                               if manifest.get("prefill_rows") == 8 and
                               os.getenv("CV84X6_QWEN4_BLOCK_PREFILL") == "1" else set())
        self.nets = {}
        self.resident_recurrence = (bool(self.fused_layers) and
                                    os.getenv("CV84X6_QWEN4_RESIDENT_STATE", "1") != "0" and
                                    getattr(model, "supports_recurrence", False))
        self.prefix_kv = (bool(self.fused_layers) and
                          os.getenv("CV84X6_QWEN4_PREFIX_KV", "1") != "0" and
                          getattr(model, "supports_prefix_kv", False))
        self.state_owner = None
        self.expert_chain = None
        if (os.getenv("CV84X6_QWEN4_EXPERT_CHAIN") == "1"
                and getattr(model, "supports_expert_chain", False)):
            self.expert_chain = self._device_experts
        net, ports = self.net("text_positions")
        if set(ports) != {"cursor", "patch"} or len(net.outputs) != 4:
            raise ValueError("Qwen4 BModel requires device M-RoPE cursor and patch inputs. "
                             "Rebuild with the matching single-BModel exporter.")

    def close(self):
        if self.state_owner is not None:
            owner = self.state_owner()
            if owner is not None:
                owner.close()
            else:
                self.model.release_recurrent()
            self.state_owner = None
        if self.prefix_kv:
            self.model.release_prefix_kv()
        self.nets.clear()

    def net(self, name):
        if name not in self.nets:
            net = self.model.Net(name)
            self.nets[name] = net, {p.name: p.data for p in net.inputs}
        return self.nets[name]

    def run(self, name, **inputs):
        net, buffers = self.net(name)
        for key, value in inputs.items():
            buffers[key][...] = value
        net.forward()
        return [p.data for p in net.outputs]

    def _fallback_to_host(self):
        owner = self.state_owner() if self.state_owner is not None else None
        if owner is not None:
            owner._read_resident(owner.recurrent)
            owner._resident.clear()
        if self.resident_recurrence:
            self.model.release_recurrent()
        if self.prefix_kv:
            self.model.release_prefix_kv()
        self.state_owner = None
        self.resident_recurrence = self.prefix_kv = False

    def attend(self, name, rows, **inputs):
        if self.prefix_kv:
            net, ports = self.net(name)
            for key, value in inputs.items():
                if key not in ("keys", "values"):
                    ports[key][...] = value
            if net.forward_prefix(rows, inputs["keys"], inputs["values"]):
                return [p.data for p in net.outputs]
            self._fallback_to_host()
        return self.run(name, **inputs)

    def _device_experts(self, layer, *inputs):
        route, _ = self.net("qwen4_route")
        bank, _ = self.net(f"qwen4_experts_{layer}_1")
        merge, _ = self.net("qwen4_merge")
        return self.model.experts(route, bank, merge, inputs)

    def image(self, pixels):
        norm, = self.run("vision_normalize", pixels=pixels)
        hidden, = self.run("qwen4_vision_stem", pixels=norm)
        cos, sin = self.run("vision_positions", rows=np.arange(pixels.shape[0], dtype=np.int32))
        for i in range(self.config["vision_config"]["depth"]):
            hidden, = self.run(f"qwen4_vision_{i}", hidden=hidden, cos=cos, sin=sin)
        features, = self.run("qwen4_vision_merger", hidden=hidden)
        return features.copy()


class TpuSequence:

    def __init__(self, volume):
        self.volume = volume
        self.length = self.position = 0
        self.history = []
        self.recurrent = {}
        self._resident = {}
        self.sparse = {}
        self.failed = False

    def _lexical(self, ids):
        run = self.volume.run
        eos = self.volume.text["eos_token_id"]
        eos = eos[0] if isinstance(eos, list) else eos
        windows = np.full((8, 3), eos, dtype=np.int32)
        for i, token in enumerate(ids):
            previous = [eos, eos, *self.history]
            windows[i] = token, previous[-1], previous[-2]
            self.history = [] if token == eos else [previous[-1], token]
        indices, = run("ple_ids", window=windows)
        pieces = {}
        for i in range(15):
            head, = run(f"ple_head_{i:02d}", row=indices[i])
            pieces[f"head_{i:02d}"] = head
        result, = run("ple_head_15", row=indices[15], **pieces)
        return result

    def _sparse(self, layer, residual, cos, sin, index=None):
        index = self.length if index is None else index
        v = self.volume
        mixed, inject = v.run(f"qwen4_sparse_gate_{layer}", residual=residual)
        name = f"qsa_group_{layer}"
        _, inputs = v.net(name)
        _, attn = v.net(f"qsa_attend_{layer}")
        _, select = v.net("qsa_select")
        if layer not in self.sparse:
            self.sparse[layer] = {
                "group": {
                    k: np.zeros_like(a)
                    for k, a in inputs.items()
                },
                "compressed": np.zeros_like(select["keys"]),
                "keys": np.zeros_like(attn["keys"]),
                "values": np.zeros_like(attn["values"]),
            }
        cache = self.sparse[layer]
        group = cache["group"]
        group_size = len(group["hidden"])
        row = index % group_size
        for key, data in (("hidden", mixed), ("cos", cos), ("sin", sin)):
            group[key][row] = data[0]
        queries, key = v.run(name, **group)
        if row + 1 == group_size:
            cache["compressed"][index // group_size] = key[0]
        indices, = v.run("qsa_select",
                         query=queries[row],
                         keys=cache["compressed"],
                         count=index + 1)
        query, gate, k, val = v.run(f"qsa_project_decode_{layer}",
                                    mixed_input=mixed,
                                    cos=cos,
                                    sin=sin)
        cache["keys"][index] = k[0]
        cache["values"][index] = val[0]
        attention, = v.attend(f"qsa_attend_{layer}", index + 1, query=query[0], gate=gate[0],
                              keys=cache["keys"], values=cache["values"], kv_indices=indices)
        updated, = v.run("attention_residual",
                         residual=residual,
                         attention=attention.reshape(1, -1),
                         injection=inject)
        return updated

    def _read_resident(self, destination):
        for layer, port in self._resident.items():
            array = np.empty_like(port)
            self.volume.model.read_recurrent(layer, array)
            destination[layer]["recurrent_state"] = array

    def _state_forward(self, layer, name, inputs, state_key, output_index):
        v = self.volume
        if not getattr(v, "resident_recurrence", False):
            return v.run(name, **inputs)
        owner = v.state_owner() if v.state_owner is not None else None
        if owner is not self:
            if owner is not None:
                owner._read_resident(owner.recurrent)
                owner._resident.clear()
            v.state_owner = weakref.ref(self)

        net, ports = v.net(name)
        reuse = layer in self._resident
        for key, value in inputs.items():
            if key != state_key or not reuse:
                ports[key][...] = value
        index = output_index % len(net.outputs)
        if net.forward_recurrent(layer, list(ports).index(state_key), index, reuse):
            outputs = [p.data for p in net.outputs]
            self._resident[layer] = outputs[index]  # shape and dtype only
            outputs[index] = None
            self.recurrent[layer].pop("recurrent_state", None)
            return outputs

        # No launch occurred. Recover all live layers before returning memory
        # and retry this graph once through the ordinary scheduler.
        v._fallback_to_host()
        inputs[state_key] = self.recurrent[layer].get("recurrent_state", 0)
        return v.run(name, **inputs)

    def close(self):
        v = self.volume
        if getattr(v, "state_owner", None) is not None and v.state_owner() is self:
            v.model.release_recurrent()
            v.state_owner = None
        self._resident.clear()
        self.failed = True

    def _dense(self, layer, name, prefix, residual, lexical):
        v = self.volume
        _, ports = v.net(name)
        inputs = {prefix + "residual": residual}
        if prefix + "ngram_rows" in ports:
            inputs[prefix + "ngram_rows"] = lexical
        state = self.recurrent.setdefault(layer, {})
        state_names = [k.removeprefix(prefix) for k in ports if k not in inputs]
        for k in state_names:
            inputs[prefix + k] = state.get(k, 0)
        if "recurrent_state" in state_names:
            index = state_names.index("recurrent_state") - len(state_names)
            out = self._state_forward(layer, name, inputs, prefix + "recurrent_state", index)
        else:
            out = v.run(name, **inputs)
        if state_names:
            for key, updated in zip(state_names, out[-len(state_names):]):
                if updated is not None:
                    state[key] = updated.copy()
            return out[:-len(state_names)]
        return out

    def _block(self, layer, residual, lexical):
        if layer in getattr(self.volume, "fused_layers", ()):
            result, = self._dense(layer, f"qwen4_layer_{layer}", "dense_", residual, lexical)
            return result
        outputs = self._dense(layer, f"qwen4_dense_{layer}_1", "", residual, lexical)
        if len(outputs) == 5:
            hidden, skip, injection, shared, logits = outputs
        else:
            hidden, injection, shared, logits = outputs
            skip = residual
        return self._experts(layer, hidden, skip, injection, shared, logits)

    def _prefill_layer(self, layer, residual, lexical):
        width = len(residual)
        name = f"qwen4_prefill_layer_{layer}_{width}"
        outputs = self._dense(layer, name, "dense_", residual, lexical)
        if self.volume.text["layer_types"][layer] == "full_attention":
            # Sparse blocks merge with the post-QSA input. The older sixth
            # port (at index one) aliases scratch overwritten by the dense graph.
            if len(outputs) == 6:
                outputs = [outputs[0], *outputs[2:]]
            hidden, inject, shared, ids, weights = outputs
            skip = residual
        else:
            hidden, skip, inject, shared, ids, weights = outputs
        banks = []
        for row in range(width):
            bank, = self.volume.run(f"qwen4_experts_{layer}_1",
                                    hidden=hidden[row:row + 1], expert_ids=ids[row:row + 1])
            banks.append(bank.copy())
        merged, = self.volume.run(f"qwen4_merge_{width}", experts=np.concatenate(banks),
                                  weights=weights, shared=shared, injection=inject, skip=skip)
        return merged.reshape(width, -1)

    def _prefill_tile(self, rows, lexical, layout):
        v = self.volume
        width = len(rows)
        # BMRuntime reuses each output port. Preserve all angles and row results
        # until every layer has consumed them.
        angles = [tuple(a.copy() for a in self._rotary(patch)) for patch, _ in layout]
        residual = np.broadcast_to(rows[:, None, :],
                                   (width, v.text["hc_count"], rows.shape[-1])).reshape(width, -1)
        for layer, kind in enumerate(v.text["layer_types"]):
            if layer == 0 and layer not in v.prefill_layers:
                residual = np.concatenate(self._first_tile(rows))
                continue
            if kind == "full_attention":
                residual = np.concatenate([
                    self._sparse(layer, residual[j:j + 1], *angles[j], index=self.length + j).copy()
                    for j in range(width)])
            if layer in v.prefill_layers:
                residual = self._prefill_layer(layer, residual, lexical)
            else:
                residual = np.concatenate([
                    self._block(layer, residual[j:j + 1], lexical[j:j + 1]).copy()
                    for j in range(width)])
        return residual[-1:]

    def _experts(self, layer, hidden, skip, injection, shared, logits):
        v = self.volume
        if getattr(v, "expert_chain", None) is not None:
            return v.expert_chain(layer, hidden, skip, injection, shared, logits)
        ids, weights = v.run("qwen4_route", logits=logits)
        expert, = v.run(f"qwen4_experts_{layer}_1", hidden=hidden, expert_ids=ids)
        updated, = v.run("qwen4_merge",
                         experts=expert,
                         weights=weights,
                         shared=shared,
                         injection=injection,
                         skip=skip)
        return updated

    def _first_tile(self, embedding):
        v = self.volume
        state = self.recurrent.setdefault(0, {})
        front = np.broadcast_to(embedding[:, None, :], (8, v.text["hc_count"], embedding.shape[-1]))
        inputs = dict(residual=front.reshape(8, -1),
                      conv_history=state.get("conv_history", 0),
                      recurrent_state=state.get("recurrent_state", 0))
        hidden, skip, inject, shared, logits, conv, recurrent = self._state_forward(
            0, "qwen4_dense_0_8", inputs, "recurrent_state", -1)
        state["conv_history"] = conv.copy()
        if recurrent is not None:
            state["recurrent_state"] = recurrent.copy()
        return [
            self._experts(0, *(a[i:i + 1] for a in (hidden, skip, inject, shared, logits))).copy()
            for i in range(8)
        ]

    def _image_features(self, ids, images):
        layout = [(-1, None)] * len(ids)
        if not images:
            return layout
        merge = self.volume.config["vision_config"]["spatial_merge_size"]
        height, width = self.volume.grid
        count = (height // merge) * (width // merge)
        image_id = self.volume.config["image_token_id"]
        at = 0
        for features in images:
            try:
                at = ids.index(image_id, at)
            except ValueError:
                raise ValueError("Extra image features") from None
            end = at + count
            if len(features) != count or ids[at:end] != [image_id] * count:
                raise ValueError("Image features and placeholders differ")
            layout[at:end] = enumerate(features)
            at = end
        if image_id in ids[at:]:
            raise ValueError("Image features and placeholders differ")
        return layout

    def _rotary(self, patch):
        cos, sin, _, cursor = self.volume.run("text_positions", cursor=self.position, patch=patch)
        self.position = int(cursor.item())
        return cos, sin

    def append(self, ids, images=()):
        if self.failed:
            raise RuntimeError("A new Qwen4 session is required after a failed dispatch")
        ids = list(ids)
        v = self.volume
        if not ids or len(ids) + self.length > v.capacity or any(t < 0 or t >= v.text["vocab_size"]
                                                                 for t in ids):
            raise ValueError("Invalid Qwen4 tokens or context length")
        layout = self._image_features(ids, images)
        try:
            for start in range(0, len(ids), 8):
                batch = ids[start:start + 8]
                embed, = v.run("token_embedding", row=batch + [0] * (8 - len(batch)))
                lexical = self._lexical(batch)
                rows = [embed[j] if feature is None else feature
                        for j, (_, feature) in enumerate(layout[start:start + len(batch)])]
                if len(batch) == 8 and not images and getattr(v, "prefill_layers", ()):
                    residual = self._prefill_tile(np.stack(rows), lexical, layout[start:start + 8])
                    self.length += 8
                    continue
                first_block = None
                if len(batch) == 8:
                    first_block = self._first_tile(np.stack(rows))
                for j in range(len(batch)):
                    index = start + j
                    cos, sin = self._rotary(layout[index][0])
                    first = rows[j]
                    residual = np.broadcast_to(first,
                                               (v.text["hc_count"], len(first))).reshape(1, -1)
                    for layer, kind in enumerate(v.text["layer_types"]):
                        if layer == 0 and first_block is not None:
                            residual = first_block[j]
                            continue
                        if kind == "full_attention":
                            residual = self._sparse(layer, residual, cos, sin)
                        residual = self._block(layer, residual, lexical[j:j + 1])
                    self.length += 1
            mixed, = v.run("qwen4_output_mix", hidden=residual)
            pieces = [
                v.run(f"qwen4_logits_{i}", hidden=mixed)[0].reshape(-1)
                for i in range(0, v.text["vocab_size"], v.slab)
            ]
            token, = v.run("pick_token", logits=np.concatenate(pieces).reshape(1, -1))
            return int(token.item())
        except BaseException:
            self.failed = True
            raise

    def snapshot(self, limit):
        if self.failed:
            raise ValueError("Cannot snapshot an incomplete append")
        sparse = {}
        for layer, cache in self.sparse.items():
            n = self.length // len(cache["group"]["hidden"])
            sparse[layer] = dict(keys=cache["keys"][:self.length],
                                 values=cache["values"][:self.length],
                                 compressed=cache["compressed"][:n],
                                 group=cache["group"])
        arrays = [a for s in self.recurrent.values() for a in s.values()]
        for c in sparse.values():
            arrays.extend([c["keys"], c["values"], c["compressed"], *c["group"].values()])
        size = sum(a.nbytes for a in arrays) + sum(p.nbytes for p in self._resident.values())
        if size > limit:
            raise ValueError("Qwen4 snapshot exceeds the host cache budget")
        snapshot = deepcopy((self.length, self.position, self.history, self.recurrent, sparse))
        self._read_resident(snapshot[3])
        return snapshot, size

    def restore(self, snapshot):
        self.length, self.position, self.history, self.recurrent, stored = deepcopy(snapshot)
        self._resident.clear()
        self.sparse = {}
        for layer, c in stored.items():
            _, ports = self.volume.net(f"qsa_attend_{layer}")
            _, select = self.volume.net("qsa_select")
            state = {"group": c["group"]}
            for key, shape in (("keys", ports["keys"]), ("values", ports["values"]),
                               ("compressed", select["keys"])):
                state[key] = np.zeros_like(shape)
                state[key][:len(c[key])] = c[key]
            self.sparse[layer] = state
        self.failed = False


def image_patches(file, config, grid):
    from PIL import Image
    h, w = grid
    v = config["vision_config"]
    p, m, t = v["patch_size"], v["spatial_merge_size"], v["temporal_patch_size"]
    with Image.open(file) as image:
        rgb = image.convert("RGB").resize((w * p, h * p), Image.Resampling.BICUBIC)
        channels = np.asarray(rgb).transpose(2, 0, 1)
    frames = np.broadcast_to(channels, (t, *channels.shape))
    patches = frames.reshape(t, 3, h // m, m, p, w // m, m, p).transpose(2, 5, 3, 6, 1, 0, 4, 7)
    return np.ascontiguousarray(patches.reshape(h * w, -1), dtype=np.float32)
