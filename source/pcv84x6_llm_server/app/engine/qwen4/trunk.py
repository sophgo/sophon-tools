"""Stateful host dispatch for compiled unpadded Qwen4 linear decoder fronts and expert banks."""
import numpy as np
import torch


class Qwen4TrunkSession:

    def __init__(self, model, layers, lexical_inputs=None):
        self.model = model
        self.layers = tuple(layers)
        self.networks = {}
        self.state = {}
        self.length = 0
        self.lexical_inputs = lexical_inputs or {}
        self.token_history = ()

    def append_tokens(self, input_ids, embeddings):
        """Prepare lexical rows from the read-only volume and run the decoder front."""
        if len(input_ids) != len(embeddings):
            raise ValueError('Token count and residual rows differ')
        prepared = {}
        history = self.token_history
        for layer, lookup in self.lexical_inputs.items():
            prepared[layer], history = lookup.prepare(input_ids, self.token_history)
        result = self.append(embeddings, prepared)
        self.token_history = history
        return result

    def _network(self, name):
        if name not in self.networks:
            net = self.model.Net(name)
            self.networks[name] = net, {port.name: port.data for port in net.inputs}
        return self.networks[name]

    @torch.inference_mode()
    def append(self, embeddings, ngram_rows=None):
        """Pass a tile of four-stream residuals and any required CPU-looked-up PLE rows."""
        ngram_rows = ngram_rows or {}
        residual = embeddings
        if residual.ndim != 2 or residual.shape[0] < 1:
            raise ValueError('Expected a nonempty tile of residual rows')
        rows = residual.shape[0]
        updated = {}
        for layer in self.layers:
            dense, ports = self._network(f'qwen4_dense_{layer}_{rows}')
            expert, expert_ports = self._network(f'qwen4_experts_{layer}_{rows}')
            np.copyto(ports['residual'], residual)
            if 'ngram_rows' in ports:
                if layer not in ngram_rows:
                    raise ValueError(f'Missing lexical embeddings for layer {layer}')
                np.copyto(ports['ngram_rows'], ngram_rows[layer])
            state_names = [
                key for key in ('conv_history', 'recurrent_state', 'ple_history') if key in ports
            ]
            for key in state_names:
                if layer in self.state:
                    np.copyto(ports[key], self.state[layer][key])
                else:
                    ports[key].fill(0)
            dense.forward()
            outputs = [port.data for port in dense.outputs]
            if not state_names:
                outputs.insert(1, residual)
            h, skip, inject, shared, logits, *states = outputs
            updated[layer] = {key: state.copy() for key, state in zip(state_names, states)}
            skip, inject, shared = (torch.from_numpy(value).bfloat16()
                                    for value in (skip, inject, shared))
            positions = expert_ports['expert_ids']
            probs, indices = torch.from_numpy(logits).float().softmax(-1).topk(positions.shape[-1])
            weights = (probs / probs.sum(-1, keepdim=True)).bfloat16()
            np.copyto(expert_ports['hidden'][0], h)
            np.copyto(positions[0], indices.int().numpy())
            expert.forward()
            result = torch.from_numpy(expert.outputs[0].data).bfloat16()
            # The reference accumulates routed values in increasing expert ID order.
            contributions = result * weights.unsqueeze(-1)
            order = indices.argsort(-1)
            total = torch.zeros_like(contributions[:, 0])
            for col in order.unbind(1):
                total += contributions[torch.arange(rows), col]
            value = total + shared
            update = inject.unsqueeze(-1) * value.unsqueeze(1)
            residual = (skip + update.flatten(1)).float().numpy()
        self.state.update(updated)
        self.length += rows
        return residual
