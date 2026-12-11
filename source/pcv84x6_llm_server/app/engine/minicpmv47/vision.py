"""Pure-PIL / NumPy vision preprocessing and Canvas 3D M-RoPE for MiniCPM-V-4.7.

Zero PyTorch / transformers dependency. Matches HuggingFace
``MiniCPMV4_6ImageProcessor``, ``MiniCPMV4_7Processor`` and
``MiniCPMV4_7Model.get_rope_index`` (canvas M-RoPE) numerically.
"""

from __future__ import annotations

import itertools
import math
from dataclasses import dataclass
from io import BytesIO
from pathlib import Path
from typing import Iterable, Sequence

import numpy as np
from PIL import Image


DEFAULT_SCALE_RESOLUTION = 448
DEFAULT_PATCH_SIZE = 14
DEFAULT_MAX_SLICE_NUMS = 9
DEFAULT_IMAGE_MEAN = (0.5, 0.5, 0.5)
DEFAULT_IMAGE_STD = (0.5, 0.5, 0.5)
DEFAULT_NUM_GRID_PER_SIDE = 70  # 980 // 14


def ensure_divide(length: float, divisor: int) -> int:
    return max(round(length / divisor) * divisor, divisor)


def find_best_resize(
    image_size: tuple[float, float],
    scale_resolution: int = DEFAULT_SCALE_RESOLUTION,
    patch_size: int = DEFAULT_PATCH_SIZE,
    downsample_mode: str = "16x",
    allow_upscale: bool = False,
) -> tuple[int, int]:
    """Compute target (height, width) divisible by ``patch_size * merge_factor``."""
    height, width = image_size
    if (height * width > scale_resolution * scale_resolution) or allow_upscale:
        aspect_ratio = width / height
        height = int(scale_resolution / math.sqrt(aspect_ratio))
        width = int(height * aspect_ratio)
    merge_factor = 2 if downsample_mode == "4x" else 4
    best_width = ensure_divide(width, patch_size * merge_factor)
    best_height = ensure_divide(height, patch_size * merge_factor)
    return best_height, best_width


def get_refine_size(
    image_size: tuple[int, int],
    grid: tuple[int, int] | list[int],
    scale_resolution: int = DEFAULT_SCALE_RESOLUTION,
    patch_size: int = DEFAULT_PATCH_SIZE,
    downsample_mode: str = "16x",
    allow_upscale: bool = True,
) -> tuple[int, int]:
    height, width = image_size
    grid_y, grid_x = int(grid[0]), int(grid[1])
    refine_width = ensure_divide(width, grid_x)
    refine_height = ensure_divide(height, grid_y)
    best_height, best_width = find_best_resize(
        (refine_height / grid_y, refine_width / grid_x),
        scale_resolution=scale_resolution,
        patch_size=patch_size,
        downsample_mode=downsample_mode,
        allow_upscale=allow_upscale,
    )
    return best_height * grid_y, best_width * grid_x


def get_sliced_grid(
    image_size: tuple[int, int],
    max_slice_nums: int = DEFAULT_MAX_SLICE_NUMS,
    scale_resolution: int = DEFAULT_SCALE_RESOLUTION,
) -> list[int] | None:
    """Return ``[num_rows, num_cols]`` slice grid or ``None`` if no slicing needed."""
    original_height, original_width = image_size
    log_ratio = math.log(original_width / original_height)
    ratio = original_width * original_height / (scale_resolution * scale_resolution)
    multiple = min(math.ceil(ratio), max_slice_nums)
    if multiple <= 1:
        return None

    best_grid = [1, 1]
    min_error = float("inf")
    for num_slices in (multiple - 1, multiple, multiple + 1):
        if num_slices <= 1 or num_slices > max_slice_nums:
            continue
        for num_rows in range(1, num_slices + 1):
            if num_slices % num_rows == 0:
                num_cols = num_slices // num_rows
                error = abs(log_ratio - math.log(num_cols / num_rows))
                if error < min_error:
                    best_grid = [num_rows, num_cols]
                    min_error = error
                elif error == min_error and num_rows > best_grid[0]:
                    best_grid = [num_rows, num_cols]
    return best_grid


def reshape_by_patch(image_chw: np.ndarray, patch_size: int = DEFAULT_PATCH_SIZE) -> np.ndarray:
    """Reshape ``[C, H, W]`` into NaViT format ``[C, patch_size, H*W/patch_size]``."""
    num_channels, height, width = image_chw.shape
    num_patches_h = height // patch_size
    num_patches_w = width // patch_size
    patches = image_chw.reshape(num_channels, num_patches_h, patch_size, num_patches_w, patch_size)
    patches = patches.transpose(0, 2, 1, 3, 4).reshape(num_channels, patch_size, -1)
    return np.ascontiguousarray(patches, dtype=np.float32)


def compute_pos_ids(
    h_patches: int,
    w_patches: int,
    num_grid_per_side: int = DEFAULT_NUM_GRID_PER_SIDE,
) -> np.ndarray:
    """Bucketize 2D patch position IDs matching HF MiniCPM-V-4.7 VisionModel."""
    # Match torch.arange(1/70, 1.0, 1/70) (float64 step arithmetic cast to float32).
    step = 1.0 / num_grid_per_side
    n_bounds = int(math.ceil((1.0 - step) / step))
    boundaries = (step + np.arange(n_bounds, dtype=np.float64) * step).astype(np.float32)
    fh = (np.arange(h_patches, dtype=np.float64) * (1.0 / h_patches)).astype(np.float32)
    fw = (np.arange(w_patches, dtype=np.float64) * (1.0 / w_patches)).astype(np.float32)
    # torch.bucketize(x, boundaries, right=True) == np.searchsorted(boundaries, x, side="right")
    bucket_h = np.searchsorted(boundaries, fh, side="right").astype(np.int32)
    bucket_w = np.searchsorted(boundaries, fw, side="right").astype(np.int32)
    return (bucket_h[:, None] * num_grid_per_side + bucket_w[None, :]).reshape(-1).astype(np.int32)


def compute_reorder_index(h: int, w: int) -> np.ndarray:
    """2x2 spatial grouping reorder index for grid ``(h, w)``."""
    h2, w2 = h // 2, w // 2
    mh = np.arange(h2, dtype=np.int32)[:, None]
    mw = np.arange(w2, dtype=np.int32)[None, :]
    p00 = (mh * 2 + 0) * w + (mw * 2 + 0)
    p01 = (mh * 2 + 0) * w + (mw * 2 + 1)
    p10 = (mh * 2 + 1) * w + (mw * 2 + 0)
    p11 = (mh * 2 + 1) * w + (mw * 2 + 1)
    return np.stack([p00, p01, p10, p11], axis=-1).reshape(-1).astype(np.int32)


@dataclass
class VisionBlock:
    """One ViT forward slice (thumbnail or detail crop) ready for BModel execution."""

    pixel_values: np.ndarray   # [1, 3, 14, h_p * w_p * 14] float32
    pos_ids: np.ndarray        # [h_p * w_p] int32
    reorder_index: np.ndarray  # [h_p * w_p] (4x) or [(h_p//2)*(w_p//2)] (16x) int32
    window_index: np.ndarray   # [h_p * w_p] (16x) or [1] (4x) int32
    reverse_index: np.ndarray  # [h_p * w_p] (16x) or [1] (4x) int32
    h_patches: int
    w_patches: int
    num_output_tokens: int
    downsample_mode: str
    token_offset: int = -1     # Position in prompt token sequence of first <|image_pad|>


@dataclass
class ProcessedImage:
    """Preprocessed image: thumbnail + detail slices, grid, and prompt placeholder."""

    blocks: list[VisionBlock]
    target_sizes: list[list[int]]  # [[h_p, w_p], ...] for [thumb, *slices]
    grid: list[int]                # [num_rows, num_cols] or [0, 0]
    placeholder: str               # Expanded <image>...</image>[<slice>...</slice>...]
    downsample_mode: str


def _open_rgb(image: Image.Image | bytes | bytearray | str | Path) -> Image.Image:
    if isinstance(image, Image.Image):
        return image.convert("RGB")
    if isinstance(image, (bytes, bytearray)):
        with Image.open(BytesIO(image)) as img:
            return img.convert("RGB")
    with Image.open(image) as img:
        return img.convert("RGB")


def _pil_to_norm_chw(
    img: Image.Image,
    mean: tuple[float, float, float] = DEFAULT_IMAGE_MEAN,
    std: tuple[float, float, float] = DEFAULT_IMAGE_STD,
) -> np.ndarray:
    arr = np.asarray(img, dtype=np.float32) * np.float32(1.0 / 255.0)
    mean_arr = np.asarray(mean, dtype=np.float32).reshape(1, 1, 3)
    std_arr = np.asarray(std, dtype=np.float32).reshape(1, 1, 3)
    arr = (arr - mean_arr) / std_arr
    return np.ascontiguousarray(arr.transpose(2, 0, 1), dtype=np.float32)


def _make_vision_block(
    patch_chw: np.ndarray,
    patch_size: int,
    downsample_mode: str,
    num_grid_per_side: int = DEFAULT_NUM_GRID_PER_SIDE,
) -> VisionBlock:
    _, h, w = patch_chw.shape
    h_p = h // patch_size
    w_p = w // patch_size
    pv = reshape_by_patch(patch_chw, patch_size)[None, :, :, :]  # [1, 3, 14, h_p*w_p*14]
    pos_ids = compute_pos_ids(h_p, w_p, num_grid_per_side=num_grid_per_side)
    if downsample_mode == "4x":
        reorder_index = compute_reorder_index(h_p, w_p)
        window_index = np.zeros(1, dtype=np.int32)
        reverse_index = np.zeros(1, dtype=np.int32)
        num_out = (h_p * w_p) // 4
    elif downsample_mode == "16x":
        window_index = compute_reorder_index(h_p, w_p)
        reverse_index = np.argsort(window_index).astype(np.int32)
        reorder_index = compute_reorder_index(h_p // 2, w_p // 2)
        num_out = (h_p * w_p) // 16
    else:
        raise ValueError(f"Unsupported downsample_mode: {downsample_mode!r}")
    return VisionBlock(
        pixel_values=pv,
        pos_ids=pos_ids,
        reorder_index=reorder_index,
        window_index=window_index,
        reverse_index=reverse_index,
        h_patches=h_p,
        w_patches=w_p,
        num_output_tokens=num_out,
        downsample_mode=downsample_mode,
    )


def preprocess_image(
    image: Image.Image | bytes | bytearray | str | Path,
    *,
    downsample_mode: str = "16x",
    max_slice_nums: int = DEFAULT_MAX_SLICE_NUMS,
    scale_resolution: int = DEFAULT_SCALE_RESOLUTION,
    patch_size: int = DEFAULT_PATCH_SIZE,
    slice_mode: bool = True,
    image_mean: tuple[float, float, float] = DEFAULT_IMAGE_MEAN,
    image_std: tuple[float, float, float] = DEFAULT_IMAGE_STD,
    num_grid_per_side: int = DEFAULT_NUM_GRID_PER_SIDE,
    image_token: str = "<|image_pad|>",
    image_start_token: str = "<image>",
    image_end_token: str = "</image>",
    slice_start_token: str = "<slice>",
    slice_end_token: str = "</slice>",
    image_id: int | None = None,
    image_id_start_token: str = "<image_id>",
    image_id_end_token: str = "</image_id>",
    max_patches: int | None = None,
) -> ProcessedImage:
    """Slice, resize (PIL BICUBIC), normalize, pack NaViT patches, and build prompt text."""
    rgb = _open_rgb(image)
    orig_w, orig_h = rgb.size
    image_size = (orig_h, orig_w)

    best_grid = get_sliced_grid(image_size, max_slice_nums, scale_resolution) if slice_mode else None

    source_h, source_w = find_best_resize(
        image_size,
        scale_resolution=scale_resolution,
        patch_size=patch_size,
        downsample_mode=downsample_mode,
        allow_upscale=(best_grid is None),
    )
    source_img = rgb.resize((source_w, source_h), resample=Image.Resampling.BICUBIC)
    patch_imgs: list[Image.Image] = [source_img]

    if best_grid is not None:
        refine_h, refine_w = get_refine_size(
            image_size,
            best_grid,
            scale_resolution=scale_resolution,
            patch_size=patch_size,
            downsample_mode=downsample_mode,
            allow_upscale=True,
        )
        refine_img = rgb.resize((refine_w, refine_h), resample=Image.Resampling.BICUBIC)
        grid_y, grid_x = best_grid
        ph, pw = refine_h // grid_y, refine_w // grid_x
        for r in range(grid_y):
            for c in range(grid_x):
                patch_imgs.append(refine_img.crop((c * pw, r * ph, (c + 1) * pw, (r + 1) * ph)))

    merge_factor = 2 if downsample_mode == "4x" else 4
    unit = patch_size * merge_factor
    blocks: list[VisionBlock] = []
    target_sizes: list[list[int]] = []
    for pimg in patch_imgs:
        if max_patches is not None and max_patches > 0:
            pw_cur, ph_cur = pimg.size
            if (ph_cur // patch_size) * (pw_cur // patch_size) > max_patches:
                scale = math.sqrt((max_patches * patch_size * patch_size) / float(ph_cur * pw_cur))
                nh = max(unit, (int(ph_cur * scale) // unit) * unit)
                nw = max(unit, (int(pw_cur * scale) // unit) * unit)
                while (nh // patch_size) * (nw // patch_size) > max_patches:
                    if nh >= nw and nh > unit:
                        nh -= unit
                    elif nw > unit:
                        nw -= unit
                    else:
                        break
                pimg = pimg.resize((nw, nh), resample=Image.Resampling.BICUBIC)
        chw = _pil_to_norm_chw(pimg, mean=image_mean, std=image_std)
        blk = _make_vision_block(
            chw,
            patch_size=patch_size,
            downsample_mode=downsample_mode,
            num_grid_per_side=num_grid_per_side,
        )
        blocks.append(blk)
        target_sizes.append([blk.h_patches, blk.w_patches])

    placeholder = image_start_token + (image_token * blocks[0].num_output_tokens) + image_end_token
    if slice_mode and best_grid is not None and best_grid[0] > 0 and best_grid[1] > 0:
        num_rows, num_cols = best_grid
        slice_tokens = [b.num_output_tokens for b in blocks[1:]]
        rows_str = []
        for r in range(num_rows):
            row_toks = slice_tokens[r * num_cols : (r + 1) * num_cols]
            rows_str.append(
                "".join(slice_start_token + image_token * n + slice_end_token for n in row_toks)
            )
        placeholder += "\n".join(rows_str)

    if image_id is not None:
        placeholder = f"{image_id_start_token}{image_id}{image_id_end_token}" + placeholder

    return ProcessedImage(
        blocks=blocks,
        target_sizes=target_sizes,
        grid=best_grid if best_grid is not None else [0, 0],
        placeholder=placeholder,
        downsample_mode=downsample_mode,
    )


# ======================== Canvas 3D M-RoPE ========================


@dataclass(frozen=True)
class MiniCPMV47SpecialIds:
    image_start_id: int = 248078   # <image>
    image_pad_id: int = 248056     # <|image_pad|>
    image_end_id: int = 248079     # </image>
    video_start_id: int = 248077   # <video>
    video_pad_id: int = 248057     # <|video_pad|>
    slice_start_id: int = 248088   # <slice>
    slice_end_id: int = 248089     # </slice>
    newline_id: int = 198          # '\n'


def _frame_end_idx(
    last_crop_end_idx: int,
    input_tokens: Sequence[int],
    markers: tuple[int, ...],
    limit: int,
) -> int:
    end_idx = last_crop_end_idx
    while end_idx < limit and input_tokens[end_idx] in markers:
        end_idx += 1
    return end_idx


def _group_visual_frames(
    input_tokens: Sequence[int],
    mm_token_type_ids: Sequence[int],
    special: MiniCPMV47SpecialIds,
):
    markers = (
        special.slice_start_id,
        special.slice_end_id,
        special.image_start_id,
        special.image_end_id,
        special.newline_id,
    )
    slice_start_id = markers[0]
    seq_len = len(input_tokens)
    groups = []
    open_slices = None
    previous_end_idx = 0

    for modality, run_iter in itertools.groupby(enumerate(mm_token_type_ids), lambda item: item[1]):
        if modality == 0:
            continue
        run = list(run_iter)
        crop = (run[0][0], run[-1][0] + 1)
        if open_slices is not None and crop[0] > 0 and input_tokens[crop[0] - 1] == slice_start_id:
            open_slices.append(crop)
        else:
            open_slices = []
            frame = (modality, crop[0], crop[1], open_slices)
            gap = input_tokens[previous_end_idx : max(crop[0] - 1, 0)]
            adjacent = bool(groups) and all(tid in markers for tid in gap)
            if adjacent:
                groups[-1][1].append(frame)
            else:
                groups.append((crop[0] - 1, [frame]))
        previous_end_idx = crop[1]

    visual_groups = []
    for group_start_idx, frames in groups:
        new_frames = [
            (
                modality,
                thumb_start_idx,
                thumb_end_idx,
                _frame_end_idx(
                    slices[-1][1] if slices else thumb_end_idx,
                    input_tokens,
                    markers,
                    seq_len,
                ),
                slices,
            )
            for modality, thumb_start_idx, thumb_end_idx, slices in frames
        ]
        group_end_idx = new_frames[-1][3]
        visual_groups.append((group_start_idx, group_end_idx, new_frames))
    return visual_groups


def get_vision_position_ids(
    start_position: int,
    grid_h: int,
    grid_w: int,
    canvas_height: int = 0,
    canvas_width: int = 0,
    h_offset: int = 0,
    w_offset: int = 0,
    spatial_merge_size: int = 1,
) -> np.ndarray:
    """3D (t, h, w) position IDs for one patch grid placed on a canvas -> shape ``[3, n]``."""
    llm_grid_h = grid_h // spatial_merge_size
    llm_grid_w = grid_w // spatial_merge_size
    canvas_height = canvas_height or llm_grid_h
    canvas_width = canvas_width or llm_grid_w
    # Match torch.linspace(0, canvas - 1, llm_grid).round().long()
    h_coords = np.rint(np.linspace(0.0, float(canvas_height - 1), llm_grid_h, dtype=np.float32)).astype(np.int32) + h_offset
    w_coords = np.rint(np.linspace(0.0, float(canvas_width - 1), llm_grid_w, dtype=np.float32)).astype(np.int32) + w_offset
    h_grid, w_grid = np.meshgrid(h_coords, w_coords, indexing="ij")
    t_grid = np.zeros_like(h_grid, dtype=np.int32)
    pos = np.stack([t_grid, h_grid, w_grid], axis=0).reshape(3, -1)
    return pos + int(start_position)


def compute_canvas_mrope_position_ids(
    input_ids: Sequence[int],
    target_sizes: Sequence[Sequence[int]] | None = None,
    *,
    downsample_mode: str = "16x",
    special: MiniCPMV47SpecialIds = MiniCPMV47SpecialIds(),
    target_sizes_videos: Sequence[Sequence[int]] | None = None,
    base_pos: int = 0,
) -> tuple[np.ndarray, int]:
    """Compute Canvas 3D M-RoPE ``position_ids`` of shape ``[3, seq_len]`` (int32).

    Returns ``(position_ids, max_posid)``.
    """
    seq_len = len(input_ids)
    if not target_sizes and not target_sizes_videos:
        pos_1d = np.arange(base_pos, base_pos + seq_len, dtype=np.int32)
        pos = np.stack([pos_1d, pos_1d, pos_1d], axis=0)
        return pos, int(base_pos + seq_len - 1) if seq_len > 0 else int(base_pos - 1)

    merge_factor = 2 if downsample_mode == "4x" else 4
    mm_token_type_ids = [
        1 if tid == special.image_pad_id else (2 if tid == special.video_pad_id else 0)
        for tid in input_ids
    ]

    grid_iters = {
        1: iter(target_sizes) if target_sizes is not None else None,
        2: iter(target_sizes_videos) if target_sizes_videos is not None else None,
    }

    curr_pos_ids = np.broadcast_to(np.arange(seq_len, dtype=np.int32), (3, seq_len)).copy()
    current_pos = int(base_pos)
    current_idx = 0

    for group_start_idx, group_end_idx, frames in _group_visual_frames(
        input_ids, mm_token_type_ids, special
    ):
        if group_start_idx > current_idx:
            text_len = group_start_idx - current_idx
            curr_pos_ids[:, current_idx:group_start_idx] = (
                np.arange(text_len, dtype=np.int32) + current_pos
            )
            current_pos += text_len

        frame_cursor_idx = group_start_idx
        for modality, thumb_start_idx, thumb_end_idx, frame_end_idx, slices in frames:
            target_sizes_thumb = next(grid_iters[modality])
            frame_start_idx = thumb_start_idx - 1

            if frame_start_idx > frame_cursor_idx:
                gap_len = frame_start_idx - frame_cursor_idx
                curr_pos_ids[:, frame_cursor_idx:frame_start_idx] = (
                    np.arange(gap_len, dtype=np.int32) + current_pos
                )
                current_pos += gap_len + 1

            frame_end_idx = min(frame_end_idx, group_end_idx)
            canvas_origin = current_pos
            halo_before_canvas = max(canvas_origin - 1, 0)

            llm_slice_h = llm_slice_w = 0
            num_rows = num_cols = 0
            canvas_height = int(target_sizes_thumb[0]) // merge_factor
            canvas_width = int(target_sizes_thumb[1]) // merge_factor
            target_sizes_first_slice = None

            if slices:
                num_cols = len(slices)
                for k in range(len(slices) - 1):
                    if slices[k + 1][0] - slices[k][1] > 2:
                        num_cols = k + 1
                        break
                num_rows = len(slices) // num_cols if num_cols > 0 else 1
                if num_rows * num_cols != len(slices):
                    num_rows, num_cols = 1, len(slices)
                target_sizes_first_slice = next(grid_iters[modality])
                llm_slice_h = int(target_sizes_first_slice[0]) // merge_factor
                llm_slice_w = int(target_sizes_first_slice[1]) // merge_factor
                canvas_height = num_rows * llm_slice_h
                canvas_width = num_cols * llm_slice_w

            curr_pos_ids[:, frame_start_idx:frame_end_idx] = canvas_origin
            curr_pos_ids[1:, frame_start_idx] = halo_before_canvas

            if thumb_end_idx < frame_end_idx:
                curr_pos_ids[1, thumb_end_idx] = canvas_origin + canvas_height
                curr_pos_ids[2, thumb_end_idx] = canvas_origin + canvas_width

            curr_pos_ids[:, thumb_start_idx:thumb_end_idx] = get_vision_position_ids(
                start_position=canvas_origin,
                grid_h=int(target_sizes_thumb[0]),
                grid_w=int(target_sizes_thumb[1]),
                canvas_height=canvas_height,
                canvas_width=canvas_width,
                spatial_merge_size=merge_factor,
            )

            for k, (slice_start_idx, slice_end_idx) in enumerate(slices):
                h_off = (k // num_cols) * llm_slice_h
                w_off = (k % num_cols) * llm_slice_w
                ts_slice = target_sizes_first_slice if k == 0 else next(grid_iters[modality])
                slice_h = int(ts_slice[0]) // merge_factor
                slice_w = int(ts_slice[1]) // merge_factor

                slice_start_marker_idx = slice_start_idx - 1
                if slice_start_marker_idx >= frame_start_idx:
                    curr_pos_ids[1, slice_start_marker_idx] = canvas_origin + h_off
                    curr_pos_ids[2, slice_start_marker_idx] = canvas_origin + w_off
                if slice_end_idx < frame_end_idx:
                    curr_pos_ids[1, slice_end_idx] = canvas_origin + h_off + slice_h - 1
                    curr_pos_ids[2, slice_end_idx] = canvas_origin + w_off + slice_w - 1

                curr_pos_ids[:, slice_start_idx:slice_end_idx] = get_vision_position_ids(
                    start_position=canvas_origin,
                    grid_h=int(ts_slice[0]),
                    grid_w=int(ts_slice[1]),
                    h_offset=h_off,
                    w_offset=w_off,
                    spatial_merge_size=merge_factor,
                )

            for k in range(len(slices) - 1):
                gap_start_idx, gap_end_idx = slices[k][1], slices[k + 1][0]
                if gap_end_idx - gap_start_idx <= 2:
                    continue
                boundary_h = (k // num_cols + 1) * llm_slice_h - 1
                right_edge_w = num_cols * llm_slice_w
                for newline_idx in range(gap_start_idx + 1, gap_end_idx - 1):
                    curr_pos_ids[1, newline_idx] = canvas_origin + boundary_h
                    curr_pos_ids[2, newline_idx] = canvas_origin + right_edge_w

            current_pos = canvas_origin + max(canvas_height, canvas_width) + 1
            frame_cursor_idx = frame_end_idx

        if frame_cursor_idx < group_end_idx:
            trail_len = group_end_idx - frame_cursor_idx
            curr_pos_ids[:, frame_cursor_idx:group_end_idx] = (
                np.arange(trail_len, dtype=np.int32) + current_pos
            )
            current_pos += trail_len
        current_idx = group_end_idx

    if current_idx < seq_len:
        curr_pos_ids[:, current_idx:seq_len] = (
            np.arange(seq_len - current_idx, dtype=np.int32) + current_pos
        )

    max_posid = int(curr_pos_ids.max()) if seq_len > 0 else int(base_pos - 1)
    return np.ascontiguousarray(curr_pos_ids, dtype=np.int32), max_posid


def find_vision_block_offsets(
    input_ids: Sequence[int],
    special: MiniCPMV47SpecialIds = MiniCPMV47SpecialIds(),
) -> list[int]:
    """Return index of the first ``<|image_pad|>`` in each ``<image>`` or ``<slice>`` block."""
    offsets: list[int] = []
    n = len(input_ids)
    for i, tid in enumerate(input_ids):
        if tid == special.image_start_id or tid == special.slice_start_id:
            if i + 1 < n and input_ids[i + 1] in (special.image_pad_id, special.video_pad_id):
                offsets.append(i + 1)
    return offsets
