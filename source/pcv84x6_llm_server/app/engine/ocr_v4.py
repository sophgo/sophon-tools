"""PP-DocLayoutV4 static encoder/decoder, query selection and D²RO order."""

from __future__ import annotations

from .aux_native import AuxNativeError, NetEngine

LABELS = ("abstract", "algorithm", "aside_text", "chart", "content", "display_formula",
          "doc_title", "figure_title", "footer", "footer_image", "footnote", "formula_number",
          "header", "header_image", "image", "inline_formula", "number", "paragraph_title",
          "reference", "reference_content", "seal", "table", "text", "vertical_text",
          "vision_footnote")


def reading_order(queries, relative, successor):
    """Rank connected chains by global precedence, then resolve local ties."""
    import numpy as np

    keys, inverse = np.unique(queries, return_inverse=True)
    select = np.ix_(keys, keys)
    prob = 1 / (1 + np.exp(-np.clip(relative[select], -80, 80)))
    np.fill_diagonal(prob, 0)
    weight = successor[select]
    edges = weight > 0
    np.fill_diagonal(edges, False)
    n = len(keys)

    # Remove the weakest edge in each directed cycle before grouping.
    def visit(u):
        active.append(u)
        seen.add(u)
        for v in np.flatnonzero(edges[u]):
            if v in active:
                path = active[active.index(v):] + [v]
                return min(zip(path, path[1:]), key=lambda edge: weight[edge])
            if v not in seen:
                cycle = visit(v)
                if cycle:
                    return cycle
        active.pop()
        return None

    while True:
        seen, active = set(), []
        for u in range(n):
            if u not in seen:
                cycle = visit(u)
                if cycle:
                    edges[cycle] = False
                    break
        else:
            break

    undirected = edges | edges.T
    pending = set(range(n))
    components = []
    while pending:
        stack = [min(pending)]
        group = []
        while stack:
            u = stack.pop()
            if u in pending:
                pending.remove(u)
                group.append(u)
                stack.extend(np.flatnonzero(undirected[u]))
        components.append(group)

    votes = prob.sum(axis=0)
    degree = edges.sum(axis=0)
    ranks = np.empty(n, dtype=int)
    rank = 0
    for group in sorted(components, key=lambda g: votes[g].mean()):
        while group:
            choices = sorted(i for i in group if degree[i] == 0)
            scores = prob[np.ix_(choices, choices)].sum(axis=1)
            i = choices[int(scores.argmax())]
            ranks[i] = rank
            rank += 1
            degree -= edges[i]
            group.remove(i)
    return ranks[inverse].tolist()


def regions(boxes, logits, relative, successor, page_hw):
    """Convert center + corner offsets to clipped source-image quadrilaterals."""
    import numpy as np

    h, w = page_hw
    # threshold = sigmoid(0) = 0.5. Preserve the official top 300 pairs.
    flat = np.flatnonzero(logits > 0)
    if not flat.size:
        return []
    top = flat[np.argsort(-logits.ravel()[flat], kind="stable")[:300]]
    queries, classes = np.unravel_index(top, logits.shape)
    b = boxes[queries]
    quads = (b[:, None, :2] + b[:, 2:].reshape(-1, 4, 2) - .5) * [w, h]
    quads = np.clip(quads, 0, [w, h])
    order = reading_order(queries, relative, successor)
    result = []
    for i, quad in enumerate(quads):
        box = np.rint([*quad.min(0), *quad.max(0)]).astype(int).tolist()
        if box[0] >= box[2] or box[1] >= box[3]:
            continue
        label = int(classes[i])
        result.append(dict(cls_id=label, label=LABELS[label], box=box, quad=quad.tolist(),
                           order=order[i], score=float(1 / (1 + np.exp(-logits[queries[i], label])))))
    return sorted(result, key=lambda r: r["order"])


class DocLayout:
    def __init__(self, directory, lib, device):
        self.encoder = NetEngine(str(directory/"ppdoclayout-v4-encoder.bmodel"), lib, device)
        try:
            self.decoder = NetEngine(str(directory/"ppdoclayout-v4-decoder.bmodel"), lib, device)
        except BaseException:
            self.encoder.close()
            raise

    def close(self):
        try:
            self.decoder.close()
        finally:
            self.encoder.close()

    def detect(self, bgr, cv):
        import numpy as np

        pixels = cv.resize(bgr, (800, 800), interpolation=cv.INTER_CUBIC)
        tensor = np.ascontiguousarray(pixels[:, :, ::-1].transpose(2, 0, 1)[None], np.float32)
        tensor *= 1 / 255.
        scores, refs, features, memory, warp = self.encoder.run(tensor)
        if not np.isfinite(scores).all():
            raise AuxNativeError("Invalid PP-DocLayoutV4 proposal scores")
        indices = np.argsort(-scores[0], kind="stable")[:300]
        outputs = self.decoder.run(refs[:, indices], features[:, indices], memory)
        if any(not np.isfinite(a).all() for a in outputs):
            raise AuxNativeError("Invalid PP-DocLayoutV4 decoder output")
        return regions(*(a[0] for a in outputs), bgr.shape[:2])
