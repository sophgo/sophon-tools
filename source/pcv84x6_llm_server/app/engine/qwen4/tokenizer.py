"""Local Qwen4 BPE. Only template segments may introduce protocol tokens."""
import base64
import json

import tiktoken


PATTERN = (
    r"(?i:'s|'t|'re|'ve|'m|'ll|'d)"
    r"|[^\r\n\p{L}\p{N}]?[\p{L}\p{M}]+"
    r"|\p{N}"
    r"| ?[^\s\p{L}\p{M}\p{N}]+[\r\n]*"
    r"|\s*[\r\n]+"
    r"|\s+(?!\S)"
    r"|\s+"
)


def load_tokenizer(directory, vocab_size):
    with (directory / "tiktoken.model").open("rb") as f:
        ranks = {base64.b64decode(word): int(rank) for word, rank in
                 (line.split() for line in f if line.strip())}
    config = json.loads((directory / "tokenizer_config.json").read_text())
    known = {int(k): v["content"] for k, v in config["added_tokens_decoder"].items()}
    if len(ranks) + 276 != vocab_size:
        raise ValueError("Qwen4 BPE size differs from the text configuration")
    specials = {known.get(i, f"<|reserved_token_{i}|>"): i for i in range(len(ranks), vocab_size)}
    return tiktoken.Encoding(name="qwen4", pat_str=PATTERN, mergeable_ranks=ranks,
                             special_tokens=specials, explicit_n_vocab=vocab_size)


class Prompt(list):
    def __init__(self, ids, images=()):
        super().__init__(ids)
        self.images = tuple(images or ())
        self.cacheable = not self.images


def encode(tokenizer, segments, images, image_id, rows):
    if isinstance(segments, str):
        segments = [(segments, False)]
    ids = []
    count = 0
    for text, special in segments:
        tokens = (tokenizer.encode(text, allowed_special="all") if special
                  else tokenizer.encode_ordinary(text))
        for token in tokens:
            if token == image_id:
                count += 1
                ids.extend([token] * rows)
            else:
                ids.append(token)
    if count != len(images or ()):
        raise ValueError("Image marker count differs from the supplied image count")
    return Prompt(ids, images)
