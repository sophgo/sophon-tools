"""CPU-side inputs from the verified Qwen4 converter runtime."""
from pathlib import Path
from types import SimpleNamespace

import torch
from PIL import Image
from safetensors import safe_open


class Config(SimpleNamespace):
    def __init__(self, data):
        super().__init__(**{k: Config(v) if isinstance(v, dict) and k.endswith("_config") else v
                            for k, v in data.items()})


class SafetensorsModelHandle:
    def __init__(self, directory):
        self.file = str(Path(directory) / "control.safetensors")

    def read(self, key):
        with safe_open(self.file, framework="pt", device="cpu") as tensors:
            value = tensors.get_tensor(key)
            if value.dtype == torch.bfloat16:
                value = value.float()
            return value.numpy()


def vision_positions(height, width, merge, head_dim, theta):
    if height % merge or width % merge or head_dim % 4:
        raise ValueError('Image grid and axial rotary dimensions must align')
    row, col = torch.meshgrid(torch.arange(height), torch.arange(width), indexing='ij')

    def ordered(x):
        return x.reshape(height // merge, merge, width // merge, merge).permute(0, 2, 1,
                                                                                3).flatten()

    row, col = ordered(row), ordered(col)
    inv = 1 / (theta**(torch.arange(0, head_dim // 2, 2).float() / (head_dim // 2)))
    phase = (torch.stack((row, col), dim=1).unsqueeze(-1) * inv).flatten(1).repeat(1, 2)
    return row, col, phase.cos(), phase.sin()


def image_pixels(file, config, preprocess, grid):
    import numpy as np

    h, w = grid
    v = config['vision_config']
    p, m, t = v['patch_size'], v['spatial_merge_size'], v['temporal_patch_size']
    with Image.open(file) as im:
        im = im.convert('RGB').resize((w * p, h * p), Image.Resampling.BICUBIC)
        values = np.asarray(im).astype(np.float64) / 255.
    mean = np.asarray(preprocess['image_mean'], dtype=np.float32)
    std = np.asarray(preprocess['image_std'], dtype=np.float32)
    values = ((values - mean) / std).astype(np.float32).transpose(2, 0, 1)
    frames = np.repeat(values[None], t, axis=0)
    patches = frames.reshape(t, 3, h // m, m, p, w // m, m, p).transpose(2, 5, 3, 6, 1, 0, 4, 7)
    return np.ascontiguousarray(patches.reshape(h * w, 3 * t * p * p))
