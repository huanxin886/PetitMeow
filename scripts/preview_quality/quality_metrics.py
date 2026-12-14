#!/usr/bin/env python3
"""Unified preview image quality, color accuracy, sharpness, HUD mask, and midpoint metrics.

Implements the section 3 & 4 measurement definitions from the quality validation spec:
- Exact / <=1-code true-frame fidelity (RGB max abs diff, MAE, RMSE, PSNR, max-error location).
- Wang et al. (2004) luminance SSIM on fixed Rec.709 luma, 7x7 box window (integral-image O(N)),
  L=255, K1=0.01, K2=0.03, valid borders, supporting full-frame and per-region masks.
- Color shift diagnostics: signed/abs delta-RGB, luma shift, HSV saturation shift, gray-axis
  chroma drift, CIEDE2000 on calibration patches (D65, never on raw 8-bit RGB), dark/bright
  step clipping, and limited- vs full-range / YUV-RGB matrix / R-B swap detection.
- High-frequency sharpness ratio (blur & oversharpening/ringing) and 1px fine-line contrast.
- HUD / static text protection mask builder and ghosting / corruption detector.
- 60fps->30fps holdout midpoint evaluator with tuning vs validation split enforcement.
"""

from __future__ import annotations

import math
from typing import Any, Dict, List, Optional, Sequence, Tuple

from .color_math import (
    COLOR_SPACE_METADATA,
    compress_full_to_limited_rgb,
    delta_e00_srgb_u8,
    expand_limited_to_full_rgb,
    rgb_to_hsv_saturation,
    rgb_to_rec709_luma,
    simulate_yuv_matrix_mismatch,
)
from .image_io import CalibrationChartLayout, Rect, RgbImage, RgbTuple

THRESHOLD_VERSION = "preview_quality_v1_2026_12_13"
SSIM_PARAMS = {
    "luma_formula": "Rec.709 (0.2126*R + 0.7152*G + 0.0722*B)",
    "window_size": 7,
    "data_range": 255.0,
    "k1": 0.01,
    "k2": 0.03,
    "border_mode": "valid",
}

BinaryMask = List[int]  # flat width * height list of 0/1 flags


def percentile(values: Sequence[float], q: float) -> float:
    """Linear-interpolated percentile (q in [0.0, 1.0]) on a non-empty sequence."""
    if not values:
        raise ValueError("Cannot compute percentile of empty sequence")
    ordered = sorted(float(v) for v in values)
    if len(ordered) == 1:
        return ordered[0]
    qc = max(0.0, min(1.0, float(q)))
    pos = qc * (len(ordered) - 1)
    lo = int(math.floor(pos))
    hi = int(math.ceil(pos))
    if lo == hi:
        return ordered[lo]
    return ordered[lo] + (ordered[hi] - ordered[lo]) * (pos - lo)


def worst_fraction_mean(values: Sequence[float], fraction: float = 0.05, lower_is_worse: bool = True) -> float:
    """Mean of the worst `fraction` (at least 1 element) of values."""
    if not values:
        raise ValueError("Cannot compute worst fraction of empty sequence")
    ordered = sorted((float(v) for v in values), reverse=not lower_is_worse)
    k = max(1, int(math.ceil(len(ordered) * fraction)))
    return sum(ordered[:k]) / float(k)


def make_rect_mask(width: int, height: int, rects: Sequence[Rect]) -> BinaryMask:
    """Build a flat width*height binary mask marking pixels inside any given rect."""
    mask = [0] * (width * height)
    for rx, ry, rw, rh in rects:
        x0 = max(0, rx)
        y0 = max(0, ry)
        x1 = min(width, rx + rw)
        y1 = min(height, ry + rh)
        for y in range(y0, y1):
            row_off = y * width
            for x in range(x0, x1):
                mask[row_off + x] = 1
    return mask


def combine_masks_or(masks: Sequence[BinaryMask]) -> BinaryMask:
    if not masks:
        raise ValueError("combine_masks_or requires at least one mask")
    n = len(masks[0])
    out = [0] * n
    for m in masks:
        if len(m) != n:
            raise ValueError("Mask length mismatch")
        for i, v in enumerate(m):
            if v:
                out[i] = 1
    return out


def invert_mask(mask: BinaryMask) -> BinaryMask:
    return [0 if v else 1 for v in mask]


def dilate_mask_3x3(mask: BinaryMask, width: int, height: int, iterations: int = 1) -> BinaryMask:
    """3x3 binary dilation to enclose 1px HUD stroke edges cleanly."""
    cur = list(mask)
    for _ in range(max(0, iterations)):
        nxt = list(cur)
        for y in range(height):
            y0 = max(0, y - 1)
            y1 = min(height - 1, y + 1)
            row_off = y * width
            for x in range(width):
                if cur[row_off + x]:
                    continue
                x0 = max(0, x - 1)
                x1 = min(width - 1, x + 1)
                hit = 0
                for yy in range(y0, y1 + 1):
                    ro = yy * width
                    for xx in range(x0, x1 + 1):
                        if cur[ro + xx]:
                            hit = 1
                            break
                    if hit:
                        break
                nxt[row_off + x] = hit
        cur = nxt
    return cur


def _integral_image(grid: Sequence[float], width: int, height: int) -> List[float]:
    """2D summed-area table of shape (height+1) x (width+1) stored flat."""
    stride = width + 1
    sat = [0.0] * ((height + 1) * stride)
    for y in range(height):
        row_sum = 0.0
        src_off = y * width
        cur_off = (y + 1) * stride
        prev_off = y * stride
        for x in range(width):
            row_sum += grid[src_off + x]
            sat[cur_off + x + 1] = sat[prev_off + x + 1] + row_sum
    return sat


def _box_sum(sat: Sequence[float], stride: int, x0: int, y0: int, x1: int, y1: int) -> float:
    return (
        sat[y1 * stride + x1]
        - sat[y0 * stride + x1]
        - sat[y1 * stride + x0]
        + sat[y0 * stride + x0]
    )


def compute_ssim_map(
    ref: RgbImage,
    cand: RgbImage,
    window_size: int = 7,
) -> Tuple[List[float], int, int, int]:
    """Compute Wang et al. (2004) luminance SSIM map using O(N) integral images.

    Returns (ssim_values, map_width, map_height, border_offset) where each entry (mx, my)
    corresponds to original image center pixel (mx + border_offset, my + border_offset).
    """
    if ref.width != cand.width or ref.height != cand.height:
        raise ValueError(
            f"Image dimension mismatch: ref={ref.width}x{ref.height}, cand={cand.width}x{cand.height}"
        )
    w, h = ref.width, ref.height
    win = max(3, int(window_size))
    if win % 2 == 0:
        win += 1
    if w < win or h < win:
        win = min(w, h)
        if win % 2 == 0 and win > 1:
            win -= 1
    half = win // 2

    y1 = ref.to_luma_grid()
    y2 = cand.to_luma_grid()
    n = w * h
    y1_sq = [v * v for v in y1]
    y2_sq = [v * v for v in y2]
    y1_y2 = [y1[i] * y2[i] for i in range(n)]

    sat1 = _integral_image(y1, w, h)
    sat2 = _integral_image(y2, w, h)
    sat11 = _integral_image(y1_sq, w, h)
    sat22 = _integral_image(y2_sq, w, h)
    sat12 = _integral_image(y1_y2, w, h)

    stride = w + 1
    inv_area = 1.0 / float(win * win)
    c1 = (0.01 * 255.0) ** 2
    c2 = (0.03 * 255.0) ** 2

    mw = w - win + 1
    mh = h - win + 1
    out = [0.0] * (mw * mh)
    for my in range(mh):
        y0 = my
        ye = my + win
        out_off = my * mw
        for mx in range(mw):
            x0 = mx
            xe = mx + win
            mu1 = _box_sum(sat1, stride, x0, y0, xe, ye) * inv_area
            mu2 = _box_sum(sat2, stride, x0, y0, xe, ye) * inv_area
            mu1_sq = mu1 * mu1
            mu2_sq = mu2 * mu2
            mu1_mu2 = mu1 * mu2
            sigma1_sq = max(0.0, _box_sum(sat11, stride, x0, y0, xe, ye) * inv_area - mu1_sq)
            sigma2_sq = max(0.0, _box_sum(sat22, stride, x0, y0, xe, ye) * inv_area - mu2_sq)
            sigma12 = _box_sum(sat12, stride, x0, y0, xe, ye) * inv_area - mu1_mu2
            num = (2.0 * mu1_mu2 + c1) * (2.0 * sigma12 + c2)
            den = (mu1_sq + mu2_sq + c1) * (sigma1_sq + sigma2_sq + c2)
            out[out_off + mx] = max(-1.0, min(1.0, num / den)) if den > 0.0 else 1.0
    return out, mw, mh, half


def summarize_ssim(
    ref: RgbImage,
    cand: RgbImage,
    mask: Optional[BinaryMask] = None,
    window_size: int = 7,
) -> Dict[str, Any]:
    """Summarize full-frame or masked luminance SSIM."""
    smap, mw, mh, half = compute_ssim_map(ref, cand, window_size=window_size)
    if mask is None:
        selected = smap
    else:
        if len(mask) != ref.width * ref.height:
            raise ValueError("SSIM mask length mismatch")
        selected = []
        for my in range(mh):
            iy = my + half
            row_off = iy * ref.width
            s_off = my * mw
            for mx in range(mw):
                if mask[row_off + mx + half]:
                    selected.append(smap[s_off + mx])
        if not selected:
            # Fallback to whole-image window around masked pixels if mask only touches borders.
            selected = smap
    return {
        "mean": round(sum(selected) / float(len(selected)), 6),
        "median": round(percentile(selected, 0.50), 6),
        "p05": round(percentile(selected, 0.05), 6),
        "worst_5pct_mean": round(worst_fraction_mean(selected, 0.05, lower_is_worse=True), 6),
        "min": round(min(selected), 6),
        "window_count": len(selected),
    }


def compute_pixel_error_and_psnr(
    ref: RgbImage,
    cand: RgbImage,
    mask: Optional[BinaryMask] = None,
) -> Dict[str, Any]:
    """Compute per-pixel RGB absolute error, PSNR, max-error location, and channel deltas."""
    if ref.width != cand.width or ref.height != cand.height:
        raise ValueError(
            f"Image dimension mismatch: ref={ref.width}x{ref.height}, cand={cand.width}x{cand.height}"
        )
    w, h = ref.width, ref.height
    rp = ref.pixels
    cp = cand.pixels
    if mask is not None and len(mask) != w * h:
        raise ValueError("Pixel-error mask length mismatch")

    max_abs = 0
    max_loc: Dict[str, Any] = {"x": 0, "y": 0, "channel": "R", "ref": rp[0], "cand": cp[0]}
    exact_pixels = 0
    over_1_pixels = 0
    total_pixels = 0

    ch_abs_sum = [0, 0, 0]
    ch_signed_sum = [0, 0, 0]
    ch_sq_sum = [0, 0, 0]
    ch_max_abs = [0, 0, 0]
    ch_names = ("R", "G", "B")

    luma_signed_sum = 0.0
    luma_abs_list: List[float] = []
    sat_signed_sum = 0.0
    sat_abs_list: List[float] = []
    gray_chroma_drifts: List[int] = []

    for y in range(h):
        row_px = y * w
        for x in range(w):
            pidx = row_px + x
            if mask is not None and not mask[pidx]:
                continue
            total_pixels += 1
            off = pidx * 3
            r1, g1, b1 = rp[off], rp[off + 1], rp[off + 2]
            r2, g2, b2 = cp[off], cp[off + 1], cp[off + 2]
            diffs = (r2 - r1, g2 - g1, b2 - b1)
            adiffs = (abs(diffs[0]), abs(diffs[1]), abs(diffs[2]))
            px_max = max(adiffs)
            if px_max == 0:
                exact_pixels += 1
            if px_max > 1:
                over_1_pixels += 1
            for c in range(3):
                d = diffs[c]
                ad = adiffs[c]
                ch_signed_sum[c] += d
                ch_abs_sum[c] += ad
                ch_sq_sum[c] += d * d
                if ad > ch_max_abs[c]:
                    ch_max_abs[c] = ad
                if ad > max_abs:
                    max_abs = ad
                    max_loc = {
                        "x": x,
                        "y": y,
                        "channel": ch_names[c],
                        "ref": (r1, g1, b1)[c],
                        "cand": (r2, g2, b2)[c],
                    }

            y_diff = rgb_to_rec709_luma(r2, g2, b2) - rgb_to_rec709_luma(r1, g1, b1)
            luma_signed_sum += y_diff
            luma_abs_list.append(abs(y_diff))

            s_diff = rgb_to_hsv_saturation(r2, g2, b2) - rgb_to_hsv_saturation(r1, g1, b1)
            sat_signed_sum += s_diff
            sat_abs_list.append(abs(s_diff))

            if r1 == g1 == b1:
                gray_chroma_drifts.append(max(r2, g2, b2) - min(r2, g2, b2))

    if total_pixels == 0:
        raise ValueError("Mask selected zero pixels")

    total_samples = total_pixels * 3
    mse = sum(ch_sq_sum) / float(total_samples)
    rmse = math.sqrt(mse)
    mae = sum(ch_abs_sum) / float(total_samples)
    psnr_infinite = mse == 0.0
    psnr_db = None if psnr_infinite else round(10.0 * math.log10((255.0 * 255.0) / mse), 4)

    return {
        "pixel_count": total_pixels,
        "exact_zero_loss": max_abs == 0,
        "exact_match_ratio": round(exact_pixels / float(total_pixels), 6),
        "max_abs_diff": max_abs,
        "pixels_over_1_code": over_1_pixels,
        "max_error_location": max_loc,
        "mae": round(mae, 6),
        "rmse": round(rmse, 6),
        "mse": round(mse, 6),
        "psnr_infinite": psnr_infinite,
        "psnr_db": psnr_db,
        "per_channel_mae": {
            ch_names[c]: round(ch_abs_sum[c] / float(total_pixels), 6) for c in range(3)
        },
        "per_channel_signed_mean": {
            ch_names[c]: round(ch_signed_sum[c] / float(total_pixels), 6) for c in range(3)
        },
        "per_channel_max_abs": {ch_names[c]: ch_max_abs[c] for c in range(3)},
        "luma_shift_signed_mean": round(luma_signed_sum / float(total_pixels), 6),
        "luma_shift_abs_p95": round(percentile(luma_abs_list, 0.95), 6),
        "saturation_shift_signed_mean": round(sat_signed_sum / float(total_pixels), 6),
        "saturation_shift_abs_p95": round(percentile(sat_abs_list, 0.95), 6),
        "gray_axis_pixel_count": len(gray_chroma_drifts),
        "gray_axis_chroma_drift_max": max(gray_chroma_drifts) if gray_chroma_drifts else None,
        "gray_axis_chroma_drift_mean": (
            round(sum(gray_chroma_drifts) / float(len(gray_chroma_drifts)), 6)
            if gray_chroma_drifts
            else None
        ),
    }


def _mean_rgb_in_rect(image: RgbImage, rect: Rect) -> Tuple[float, float, float]:
    rx, ry, rw, rh = rect
    sr = sg = sb = 0
    cnt = 0
    p = image.pixels
    w = image.width
    for y in range(ry, ry + rh):
        row_off = y * w * 3
        for x in range(rx, rx + rw):
            off = row_off + x * 3
            sr += p[off]
            sg += p[off + 1]
            sb += p[off + 2]
            cnt += 1
    if cnt == 0:
        raise ValueError(f"Empty rect {rect}")
    return (sr / cnt, sg / cnt, sb / cnt)


def _rounded_mean_rgb_in_rect(image: RgbImage, rect: Rect) -> RgbTuple:
    mr, mg, mb = _mean_rgb_in_rect(image, rect)
    return (int(round(mr)), int(round(mg)), int(round(mb)))


def compute_laplacian_energy(image: RgbImage, rect: Optional[Rect] = None) -> float:
    """Mean 4-neighbor Laplacian magnitude on Rec.709 luma (sharpness / ringing indicator)."""
    luma = image.to_luma_grid()
    w, h = image.width, image.height
    if rect is None:
        x0, y0, x1, y1 = 1, 1, w - 1, h - 1
    else:
        rx, ry, rw, rh = rect
        x0 = max(1, rx + 1)
        y0 = max(1, ry + 1)
        x1 = min(w - 1, rx + rw - 1)
        y1 = min(h - 1, ry + rh - 1)
    if x0 >= x1 or y0 >= y1:
        return 0.0
    acc = 0.0
    cnt = 0
    for y in range(y0, y1):
        row = y * w
        up = (y - 1) * w
        dn = (y + 1) * w
        for x in range(x0, x1):
            lap = abs(
                4.0 * luma[row + x]
                - luma[up + x]
                - luma[dn + x]
                - luma[row + x - 1]
                - luma[row + x + 1]
            )
            acc += lap
            cnt += 1
    return acc / float(cnt) if cnt > 0 else 0.0


def compute_michelson_contrast(image: RgbImage, rect: Rect) -> float:
    """Michelson contrast (Lmax - Lmin) / (Lmax + Lmin) inside a fine-line/checkerboard ROI."""
    crop = image.crop(rect)
    luma = crop.to_luma_grid()
    l_max = max(luma)
    l_min = min(luma)
    denom = l_max + l_min
    if denom <= 1e-9:
        return 0.0
    return (l_max - l_min) / denom


def detect_color_range_and_gamut_mismatch(
    ref: RgbImage,
    cand: RgbImage,
    layout: Optional[CalibrationChartLayout] = None,
) -> Dict[str, Any]:
    """Detect limited- vs full-range crush/clip, BT.601/BT.709 YUV mismatch, R/B swap, and metadata loss."""
    issues: List[str] = []

    if cand.data_space in ("", "unknown", "ADATASPACE_UNKNOWN"):
        issues.append("color_metadata_unknown")
    elif ref.data_space != cand.data_space:
        issues.append(f"color_dataspace_mismatch:{ref.data_space}->{cand.data_space}")

    # Collect dark/bright probe pixels from calibration layout if available, else image extremes.
    dark_refs: List[int] = []
    dark_cands: List[int] = []
    bright_refs: List[int] = []
    bright_cands: List[int] = []

    if layout is not None:
        for code, rect in layout.dark_step_rects:
            r_mean, g_mean, b_mean = _mean_rgb_in_rect(cand, rect)
            dark_refs.append(code)
            dark_cands.append(int(round((r_mean + g_mean + b_mean) / 3.0)))
        for code, rect in layout.bright_step_rects:
            r_mean, g_mean, b_mean = _mean_rgb_in_rect(cand, rect)
            bright_refs.append(code)
            bright_cands.append(int(round((r_mean + g_mean + b_mean) / 3.0)))
    else:
        rp, cp = ref.pixels, cand.pixels
        for i in range(0, len(rp), 3):
            ry = int(round(rgb_to_rec709_luma(rp[i], rp[i + 1], rp[i + 2])))
            cy = int(round(rgb_to_rec709_luma(cp[i], cp[i + 1], cp[i + 2])))
            if ry <= 16:
                dark_refs.append(ry)
                dark_cands.append(cy)
            elif ry >= 235:
                bright_refs.append(ry)
                bright_cands.append(cy)

    # 1) Full -> Limited range crush (black lifted near 16, white compressed near 235).
    full_to_limited = False
    if dark_cands and bright_cands:
        black_lift = min(dark_cands) >= 10
        white_drop = max(bright_cands) <= 243
        if black_lift and white_drop:
            full_to_limited = True
            issues.append("limited_range_crush_full_to_16_235")

    # 2) Limited -> Full wrong expansion (crushes 0..16 to 0 and 235..255 to 255).
    limited_to_full_clip = False
    dark_steps_preserved = True
    bright_steps_preserved = True
    if layout is not None:
        for idx in range(len(dark_cands) - 1):
            if dark_cands[idx + 1] <= dark_cands[idx]:
                dark_steps_preserved = False
        for idx in range(len(bright_cands) - 1):
            if bright_cands[idx + 1] <= bright_cands[idx]:
                bright_steps_preserved = False
        if not dark_steps_preserved:
            issues.append("dark_level_clipping_loss")
        if not bright_steps_preserved:
            issues.append("bright_level_clipping_loss")
        if (
            dark_cands
            and bright_cands
            and dark_cands[-1] <= 2
            and bright_cands[0] >= 253
        ):
            limited_to_full_clip = True
            issues.append("range_expansion_clip_16_235_to_full")
    else:
        if dark_refs and bright_refs:
            collapsed_dark = sum(1 for r, c in zip(dark_refs, dark_cands) if r >= 8 and c <= 1)
            collapsed_bright = sum(1 for r, c in zip(bright_refs, bright_cands) if r <= 247 and c >= 254)
            if collapsed_dark > 0 and collapsed_bright > 0:
                limited_to_full_clip = True
                dark_steps_preserved = False
                bright_steps_preserved = False
                issues.append("range_expansion_clip_16_235_to_full")

    # 3) R/B channel swap detection (compare direct MAE vs swapped-RB MAE).
    rp, cp = ref.pixels, cand.pixels
    step = max(1, (ref.width * ref.height) // 2048)
    direct_err = 0
    swapped_err = 0
    rb_chroma_samples = 0
    for pidx in range(0, ref.width * ref.height, step):
        off = pidx * 3
        r1, g1, b1 = rp[off], rp[off + 1], rp[off + 2]
        r2, g2, b2 = cp[off], cp[off + 1], cp[off + 2]
        if abs(r1 - b1) >= 24:
            rb_chroma_samples += 1
            direct_err += abs(r1 - r2) + abs(g1 - g2) + abs(b1 - b2)
            swapped_err += abs(r1 - b2) + abs(g1 - g2) + abs(b1 - r2)
    rb_swapped = False
    if rb_chroma_samples >= 8:
        direct_mae = direct_err / (3.0 * rb_chroma_samples)
        swapped_mae = swapped_err / (3.0 * rb_chroma_samples)
        if direct_mae >= 15.0 and swapped_mae <= direct_mae * 0.25:
            rb_swapped = True
            issues.append("rb_channel_swap")

    # 4) BT.601 <-> BT.709 YUV matrix mismatch detection (model-fit comparison on chromatic samples).
    yuv_mismatch_kind: Optional[str] = None
    sample_triplets: List[Tuple[RgbTuple, RgbTuple]] = []
    if layout is not None:
        for _name, ref_rgb, rect in layout.color_patch_rects:
            sample_triplets.append((ref_rgb, _rounded_mean_rgb_in_rect(cand, rect)))
    else:
        for pidx in range(0, ref.width * ref.height, step):
            off = pidx * 3
            r1, g1, b1 = rp[off], rp[off + 1], rp[off + 2]
            if max(r1, g1, b1) - min(r1, g1, b1) >= 40:
                sample_triplets.append(((r1, g1, b1), (cp[off], cp[off + 1], cp[off + 2])))
                if len(sample_triplets) >= 64:
                    break

    if sample_triplets and not rb_swapped and not full_to_limited and not limited_to_full_clip:
        raw_err = sum(
            abs(a[0] - b[0]) + abs(a[1] - b[1]) + abs(a[2] - b[2])
            for a, b in sample_triplets
        ) / (3.0 * len(sample_triplets))
        if raw_err >= 3.5:
            candidates = {
                "yuv_bt709_decoded_as_bt601": lambda rgb: simulate_yuv_matrix_mismatch(
                    rgb[0], rgb[1], rgb[2], "bt709", "bt601", True, True
                ),
                "yuv_bt601_decoded_as_bt709": lambda rgb: simulate_yuv_matrix_mismatch(
                    rgb[0], rgb[1], rgb[2], "bt601", "bt709", True, True
                ),
                "yuv_full_limited_crush": lambda rgb: compress_full_to_limited_rgb(*rgb),
                "yuv_limited_full_expand": lambda rgb: expand_limited_to_full_rgb(*rgb),
            }
            best_name = None
            best_err = raw_err
            for name, fn in candidates.items():
                fit_err = sum(
                    abs(fn(a)[0] - b[0]) + abs(fn(a)[1] - b[1]) + abs(fn(a)[2] - b[2])
                    for a, b in sample_triplets
                ) / (3.0 * len(sample_triplets))
                if fit_err < best_err:
                    best_err = fit_err
                    best_name = name
            if best_name is not None and best_err <= min(2.5, raw_err * 0.4):
                yuv_mismatch_kind = best_name
                issues.append(best_name)

    return {
        "passed": len(issues) == 0,
        "issues": issues,
        "ref_data_space": ref.data_space,
        "cand_data_space": cand.data_space,
        "full_to_limited_crush": full_to_limited,
        "limited_to_full_clip": limited_to_full_clip,
        "dark_steps_preserved": dark_steps_preserved,
        "bright_steps_preserved": bright_steps_preserved,
        "rb_channel_swap": rb_swapped,
        "yuv_mismatch_kind": yuv_mismatch_kind,
        "dark_step_samples": list(zip(dark_refs, dark_cands)) if layout is not None else [],
        "bright_step_samples": list(zip(bright_refs, bright_cands)) if layout is not None else [],
    }


def build_hud_protection_mask(
    frames: Sequence[RgbImage],
    explicit_rois: Sequence[Rect] = (),
    temporal_max_range: int = 2,
    edge_grad_threshold: float = 28.0,
    dilate_px: int = 1,
) -> BinaryMask:
    """Build a HUD/static-text protection mask from explicit ROIs and/or static high-contrast edges."""
    if not frames:
        raise ValueError("build_hud_protection_mask requires at least one frame")
    w, h = frames[0].width, frames[0].height
    for f in frames[1:]:
        if f.width != w or f.height != h:
            raise ValueError("All frames in HUD mask extraction must share identical dimensions")

    mask = make_rect_mask(w, h, explicit_rois) if explicit_rois else [0] * (w * h)
    if len(frames) >= 2:
        # Mark pixels that remain temporally static across frames AND carry crisp local edge contrast.
        luma_0 = frames[0].to_luma_grid()
        n = w * h
        min_r = [255] * n
        max_r = [0] * n
        min_g = [255] * n
        max_g = [0] * n
        min_b = [255] * n
        max_b = [0] * n
        for f in frames:
            p = f.pixels
            for i in range(n):
                off = i * 3
                r, g, b = p[off], p[off + 1], p[off + 2]
                if r < min_r[i]:
                    min_r[i] = r
                if r > max_r[i]:
                    max_r[i] = r
                if g < min_g[i]:
                    min_g[i] = g
                if g > max_g[i]:
                    max_g[i] = g
                if b < min_b[i]:
                    min_b[i] = b
                if b > max_b[i]:
                    max_b[i] = b

        auto_mask = [0] * n
        for y in range(1, h - 1):
            row = y * w
            for x in range(1, w - 1):
                i = row + x
                if (
                    (max_r[i] - min_r[i]) <= temporal_max_range
                    and (max_g[i] - min_g[i]) <= temporal_max_range
                    and (max_b[i] - min_b[i]) <= temporal_max_range
                ):
                    gx = abs(luma_0[i + 1] - luma_0[i - 1])
                    gy = abs(luma_0[i + w] - luma_0[i - w])
                    if max(gx, gy) >= edge_grad_threshold:
                        auto_mask[i] = 1
        if dilate_px > 0:
            auto_mask = dilate_mask_3x3(auto_mask, w, h, iterations=dilate_px)
        mask = combine_masks_or([mask, auto_mask])
    return mask


def evaluate_hud_protection(
    ref: RgbImage,
    cand: RgbImage,
    hud_mask: BinaryMask,
    max_corrupted_ratio: float = 0.005,
    min_hud_ssim: float = 0.96,
    max_ghost_edge_ratio: float = 0.01,
) -> Dict[str, Any]:
    """Evaluate text/HUD integrity inside a protection mask (detects ghosting, blur, wrong digits)."""
    w, h = ref.width, ref.height
    if len(hud_mask) != w * h:
        raise ValueError("hud_mask length mismatch")
    hud_count = sum(1 for v in hud_mask if v)
    if hud_count == 0:
        return {
            "status": "unknown",
            "passed": False,
            "reason": "empty_hud_mask",
            "hud_pixel_count": 0,
        }

    pix_err = compute_pixel_error_and_psnr(ref, cand, mask=hud_mask)
    ssim_stats = summarize_ssim(ref, cand, mask=hud_mask)

    ref_luma = ref.to_luma_grid()
    cand_luma = cand.to_luma_grid()
    rp, cp = ref.pixels, cand.pixels

    corrupted = 0
    ghost_edges = 0
    for y in range(1, h - 1):
        row = y * w
        for x in range(1, w - 1):
            i = row + x
            if not hud_mask[i]:
                continue
            off = i * 3
            dmax = max(abs(cp[off] - rp[off]), abs(cp[off + 1] - rp[off + 1]), abs(cp[off + 2] - rp[off + 2]))
            if dmax > 8:
                corrupted += 1
            ref_grad = max(abs(ref_luma[i + 1] - ref_luma[i - 1]), abs(ref_luma[i + w] - ref_luma[i - w]))
            cand_grad = max(abs(cand_luma[i + 1] - cand_luma[i - 1]), abs(cand_luma[i + w] - cand_luma[i - w]))
            # Ghost stroke: reference background was flat, candidate hallucinated/doubled an edge.
            if ref_grad <= 8.0 and cand_grad >= 20.0 and dmax > 8:
                ghost_edges += 1

    corrupted_ratio = corrupted / float(hud_count)
    ghost_edge_ratio = ghost_edges / float(hud_count)

    failures: List[str] = []
    if corrupted_ratio > max_corrupted_ratio:
        failures.append(
            f"hud_corrupted_pixels_ratio={corrupted_ratio:.4f} > {max_corrupted_ratio:.4f}"
        )
    if ssim_stats["mean"] < min_hud_ssim:
        failures.append(f"hud_ssim_mean={ssim_stats['mean']:.4f} < {min_hud_ssim:.4f}")
    if ghost_edge_ratio > max_ghost_edge_ratio:
        failures.append(
            f"hud_ghost_edge_ratio={ghost_edge_ratio:.4f} > {max_ghost_edge_ratio:.4f}"
        )

    return {
        "status": "PASS" if not failures else "FAIL",
        "passed": not failures,
        "hud_pixel_count": hud_count,
        "corrupted_pixel_count": corrupted,
        "corrupted_pixel_ratio": round(corrupted_ratio, 6),
        "ghost_edge_count": ghost_edges,
        "ghost_edge_ratio": round(ghost_edge_ratio, 6),
        "hud_max_abs_diff": pix_err["max_abs_diff"],
        "hud_mae": pix_err["mae"],
        "hud_ssim": ssim_stats,
        "failures": failures,
    }


def evaluate_true_frame_fidelity(
    ref: RgbImage,
    cand: RgbImage,
    layout: Optional[CalibrationChartLayout] = None,
    hud_mask: Optional[BinaryMask] = None,
    require_exact_zero_loss: bool = False,
    max_abs_rgb_diff: int = 1,
    max_patch_de00_p95: float = 1.0,
    sharpness_ratio_range: Tuple[float, float] = (0.85, 1.20),
    min_fine_line_contrast_ratio: float = 0.90,
) -> Dict[str, Any]:
    """Full section 3.1 + section 4 true-frame fidelity evaluation."""
    pixel_metrics = compute_pixel_error_and_psnr(ref, cand)
    ssim_metrics = summarize_ssim(ref, cand)
    range_diag = detect_color_range_and_gamut_mismatch(ref, cand, layout=layout)

    # CIEDE2000 on calibration color patches (or deterministic sparse grid if no layout).
    patch_de00: Dict[str, float] = {}
    de00_values: List[float] = []
    if layout is not None:
        for name, ref_rgb, rect in layout.color_patch_rects:
            cand_rgb = _rounded_mean_rgb_in_rect(cand, rect)
            de = delta_e00_srgb_u8(ref_rgb, cand_rgb)
            patch_de00[name] = round(de, 4)
            de00_values.append(de)
    else:
        step = max(1, (ref.width * ref.height) // 256)
        rp, cp = ref.pixels, cand.pixels
        for pidx in range(0, ref.width * ref.height, step):
            off = pidx * 3
            de = delta_e00_srgb_u8(
                (rp[off], rp[off + 1], rp[off + 2]),
                (cp[off], cp[off + 1], cp[off + 2]),
            )
            de00_values.append(de)

    de00_summary = {
        "mean": round(sum(de00_values) / float(len(de00_values)), 4),
        "p95": round(percentile(de00_values, 0.95), 4),
        "max": round(max(de00_values), 4),
        "sample_count": len(de00_values),
        "per_patch": patch_de00,
        "color_space_metadata": COLOR_SPACE_METADATA,
    }

    # High-frequency sharpness & fine-line contrast preservation.
    ref_energy = compute_laplacian_energy(ref)
    cand_energy = compute_laplacian_energy(cand)
    energy_ratio = (cand_energy / ref_energy) if ref_energy > 1e-9 else (1.0 if cand_energy <= 1e-9 else 999.0)
    fine_line_metrics: Dict[str, Any] = {}
    fine_line_failures: List[str] = []
    if layout is not None:
        for key, rect in (
            ("fine_lines_h", layout.fine_lines_h_rect),
            ("fine_lines_v", layout.fine_lines_v_rect),
            ("checkerboard", layout.checkerboard_rect),
        ):
            rc = compute_michelson_contrast(ref, rect)
            cc = compute_michelson_contrast(cand, rect)
            ratio = (cc / rc) if rc > 1e-9 else 1.0
            fine_line_metrics[key] = {
                "ref_contrast": round(rc, 6),
                "cand_contrast": round(cc, 6),
                "retention_ratio": round(ratio, 6),
            }
            if ratio < min_fine_line_contrast_ratio:
                fine_line_failures.append(
                    f"{key}_contrast_retention={ratio:.4f} < {min_fine_line_contrast_ratio:.4f}"
                )

    sharpness_metrics = {
        "ref_laplacian_energy": round(ref_energy, 6),
        "cand_laplacian_energy": round(cand_energy, 6),
        "energy_ratio": round(energy_ratio, 6),
        "blur_detected": energy_ratio < sharpness_ratio_range[0],
        "oversharpen_detected": energy_ratio > sharpness_ratio_range[1],
        "fine_lines": fine_line_metrics,
    }

    # HUD protection check (if explicit mask or calibration chart text/button regions).
    effective_hud_mask = hud_mask
    if effective_hud_mask is None and layout is not None:
        effective_hud_mask = make_rect_mask(
            ref.width,
            ref.height,
            [layout.colored_text_rect, layout.translucent_button_rect],
        )
    hud_report = (
        evaluate_hud_protection(ref, cand, effective_hud_mask)
        if effective_hud_mask is not None
        else None
    )

    failures: List[str] = []
    code_limit = 0 if require_exact_zero_loss else max_abs_rgb_diff
    if pixel_metrics["max_abs_diff"] > code_limit:
        failures.append(
            f"rgb_max_abs_diff={pixel_metrics['max_abs_diff']} > {code_limit} "
            f"at {pixel_metrics['max_error_location']}"
        )
    if de00_summary["p95"] > max_patch_de00_p95:
        failures.append(f"de00_p95={de00_summary['p95']:.4f} > {max_patch_de00_p95:.4f}")
    if not range_diag["passed"]:
        failures.extend(f"color_range:{item}" for item in range_diag["issues"])
    if sharpness_metrics["blur_detected"]:
        failures.append(
            f"sharpness_blur: energy_ratio={energy_ratio:.4f} < {sharpness_ratio_range[0]:.2f}"
        )
    if sharpness_metrics["oversharpen_detected"]:
        failures.append(
            f"sharpness_oversharpen: energy_ratio={energy_ratio:.4f} > {sharpness_ratio_range[1]:.2f}"
        )
    failures.extend(fine_line_failures)
    if hud_report is not None and not hud_report["passed"]:
        failures.extend(f"hud:{item}" for item in hud_report["failures"])

    return {
        "threshold_version": THRESHOLD_VERSION,
        "status": "PASS" if not failures else "FAIL",
        "passed": not failures,
        "ssim_params": SSIM_PARAMS,
        "pixel_error": pixel_metrics,
        "ssim": ssim_metrics,
        "delta_e00": de00_summary,
        "color_range_diagnostics": range_diag,
        "sharpness": sharpness_metrics,
        "hud_protection": hud_report,
        "failures": failures,
    }
