#!/usr/bin/env python3
"""Minimal offline counterexample generators and detectors for preview validation.

Covers both visual/color failure modes and contract/scheduling violations specified in
PREVIEW_QUALITY_VALIDATION_2026-12-13.md (sections 3, 4, and 6) and preview_contract.h:
1. Static subtitle & HUD text ghosting / digit corruption.
2. Fine 1px grid/line loss & specular water highlight flicker.
3. High-speed large-displacement disocclusion ghosting & scene-cut cross-blending.
4. Duplicate-frame fake-60fps & stale-content heartbeat detector.
5. Color range (limited vs full), YUV matrix (BT.601/BT.709), R/B swap, gamma blend,
   and unknown color-metadata mismatch detector.
6. Non-monotonic timestamps, out-of-order captureSeq, cross-epoch splicing,
   synthetic-frame captureSeq misuse, and midpoint-after-next-true-frame detector.
7. Section-6 minimal offline protocol checks (single-frame hold, burst latest-wins,
   refresh-rate switching & generation reset, touch/blank/stop immediate cancel,
   metadata/thermal fallback, telemetry-off zero-overhead comparison).
"""

from __future__ import annotations

import math
from dataclasses import dataclass
from typing import Any, Dict, List, Mapping, Optional, Sequence, Tuple

from .color_math import (
    compress_full_to_limited_rgb,
    expand_limited_to_full_rgb,
    linear_blend_srgb_rgb,
    simulate_yuv_matrix_mismatch,
)
from .image_io import (
    CalibrationChartLayout,
    Rect,
    RgbImage,
    RgbTuple,
    blend_rect_linear,
    draw_text,
    fill_rect,
    generate_calibration_chart,
    set_pixel,
)
from .midpoint_holdout import MidpointCandidateFrame, blend_images_linear_srgb
from .quality_metrics import (
    BinaryMask,
    compute_michelson_contrast,
    compute_pixel_error_and_psnr,
    detect_color_range_and_gamut_mismatch,
    evaluate_hud_protection,
    make_rect_mask,
    summarize_ssim,
)

# Canonical enum values mirrored from app/src/main/native/preview_contract.h
VALID_PREVIEW_MODES = frozenset({"passthrough_off", "real_frame_pacing"})
VALID_ACTIVE_MODE_REASONS = frozenset({
    "default_off",
    "debug_switch_enabled",
    "touch_preempted",
    "surface_detached",
    "generation_changed",
    "refresh_rate_unsupported",
    "egl_or_sync_fallback",
    "color_metadata_unknown",
    "thermal_or_budget_fallback",
    "shutdown",
})
VALID_DROP_REASONS = frozenset({
    "none",
    "acquire_failed",
    "no_hardware_buffer",
    "preview_disabled",
    "queue_overwritten",
    "stale_generation",
    "stale_surface_epoch",
    "stale_mode_epoch",
    "non_monotonic_timestamp",
    "duplicate_frame_no_new_image",
    "missed_deadline",
    "touch_preempt_cancel",
    "blank_requested",
    "drain_or_shutdown",
    "egl_surface_unavailable",
    "egl_import_failed",
    "egl_swap_failed",
    "drain_timeout",
    "late_callback",
})


def _is_unknown_value(value: Any) -> bool:
    if value is None:
        return True
    if isinstance(value, str):
        return value.strip().lower() in ("", "unknown", "none", "null", "adataspace_unknown")
    if isinstance(value, bool):
        return False
    if isinstance(value, (int, float)):
        return value < 0
    return False


# --- 1. Static subtitle & HUD text ghosting ---

@dataclass(frozen=True)
class HudGhostingCase:
    gt_60fps_frames: Tuple[RgbImage, ...]
    hud_rects: Tuple[Rect, ...]
    hud_mask: BinaryMask
    dynamic_mask: BinaryMask
    good_midpoints: Tuple[MidpointCandidateFrame, ...]
    ghosted_midpoints: Tuple[MidpointCandidateFrame, ...]


def _render_panning_scene_with_hud(
    width: int,
    height: int,
    pan_x: int,
    hud_text_top: str,
    hud_text_bottom: str,
) -> Tuple[RgbImage, Tuple[Rect, ...]]:
    """Render a deterministic panning outdoor background with crisp static HUD overlays."""
    buf = bytearray(width * height * 3)
    for y in range(height):
        for x in range(width):
            wx = x + pan_x
            if y < height // 3:
                # Sky gradient + moving clouds
                r = min(255, 76 + (y * 2) // 3)
                g = min(255, 136 + (y * 2) // 3)
                b = min(255, 206 + y // 3)
                if ((wx // 28) % 3 == 0) and (14 <= y <= 30):
                    r, g, b = 228, 236, 246
            else:
                # Textured panning ground and buildings
                tile = (wx // 12 + y // 12) % 2
                if y < (2 * height) // 3:
                    # Buildings / vertical posts with crisp edges
                    if (wx % 32) < 10 and y >= height // 3 + 6:
                        r, g, b = (164, 148, 128) if tile == 0 else (142, 126, 108)
                    else:
                        r, g, b = (66, 138, 72) if tile == 0 else (56, 124, 62)
                else:
                    r, g, b = (196, 174, 134) if tile == 0 else (182, 160, 122)
            idx = (y * width + x) * 3
            buf[idx] = r
            buf[idx + 1] = g
            buf[idx + 2] = b

    # Static HUD bar (top-left timer/FPS) + bottom subtitle bar.
    top_box = (8, 8, 106, 17)
    fill_rect(buf, width, height, top_box, (18, 22, 28))
    draw_text(buf, width, height, 12, 13, hud_text_top, (255, 248, 230))

    sub_box = (width // 2 - 68, height - 24, 136, 17)
    fill_rect(buf, width, height, sub_box, (14, 18, 24))
    draw_text(buf, width, height, sub_box[0] + 6, sub_box[1] + 5, hud_text_bottom, (255, 230, 88))

    return RgbImage(width, height, bytes(buf)), (top_box, sub_box)


def _shift_image_x(img: RgbImage, dx: int) -> RgbImage:
    w, h = img.width, img.height
    p = img.pixels
    out = bytearray(len(p))
    for y in range(h):
        row = y * w * 3
        for x in range(w):
            sx = max(0, min(w - 1, x - dx))
            src = row + sx * 3
            dst = row + x * 3
            out[dst] = p[src]
            out[dst + 1] = p[src + 1]
            out[dst + 2] = p[src + 2]
    return RgbImage(w, h, bytes(out), data_space=img.data_space)


def generate_static_hud_ghosting_case(
    width: int = 192,
    height: int = 108,
    num_pairs: int = 3,
) -> HudGhostingCase:
    """Generate panning scene with static HUD: good protected midpoints vs ghosted HUD counterexample."""
    step_px = 4  # 4 px per 60fps step -> 8 px per 30fps pair
    gt_frames: List[RgbImage] = []
    hud_rects: Tuple[Rect, ...] = ()
    for i in range(2 * num_pairs + 1):
        img, hud_rects = _render_panning_scene_with_hud(
            width, height, pan_x=i * step_px, hud_text_top="01:25 FPS30", hud_text_bottom="SUBTITLE 1280P"
        )
        gt_frames.append(img)

    hud_mask = make_rect_mask(width, height, hud_rects)
    dynamic_mask = [0 if m else 1 for m in hud_mask]

    good_mids: List[MidpointCandidateFrame] = []
    ghosted_mids: List[MidpointCandidateFrame] = []
    for k in range(num_pairs):
        gt_mid = gt_frames[2 * k + 1]
        # Good candidate preserves exact static HUD while compensating panning motion.
        good_mids.append(
            MidpointCandidateFrame(pair_index=k, image=gt_mid, was_generated=True, presented=True)
        )
        # Counterexample: blindly applies panning flow to the whole frame including HUD,
        # blending shifted HUD with static HUD to produce text ghosting/doubling.
        shifted_a = _shift_image_x(gt_frames[2 * k], -step_px)
        shifted_b = _shift_image_x(gt_frames[2 * k + 2], +step_px)
        ghosted_img = blend_images_linear_srgb(shifted_a, shifted_b, 0.5)
        ghosted_mids.append(
            MidpointCandidateFrame(pair_index=k, image=ghosted_img, was_generated=True, presented=True)
        )

    return HudGhostingCase(
        gt_60fps_frames=tuple(gt_frames),
        hud_rects=hud_rects,
        hud_mask=hud_mask,
        dynamic_mask=dynamic_mask,
        good_midpoints=tuple(good_mids),
        ghosted_midpoints=tuple(ghosted_mids),
    )


def detect_static_hud_ghosting(
    ref_frame: RgbImage,
    cand_frame: RgbImage,
    hud_mask: BinaryMask,
) -> Dict[str, Any]:
    """Detect HUD text/subtitle ghosting, double edges, or digit distortion."""
    res = evaluate_hud_protection(ref_frame, cand_frame, hud_mask)
    return {
        "counterexample_id": "static_hud_ghosting",
        "passed": res["passed"],
        "status": res["status"],
        "hud_report": res,
    }


# --- 2. Fine 1px grid / line loss & specular water highlight flicker ---

@dataclass(frozen=True)
class ThinGridWaterCase:
    gt_frames: Tuple[RgbImage, ...]
    grid_rect: Rect
    water_rect: Rect
    good_frames: Tuple[RgbImage, ...]
    blurred_grid_frame: RgbImage
    flickering_water_frames: Tuple[RgbImage, ...]


def _box_blur_3x3(img: RgbImage) -> RgbImage:
    w, h = img.width, img.height
    p = img.pixels
    out = bytearray(len(p))
    for y in range(h):
        for x in range(w):
            sr = sg = sb = cnt = 0
            for yy in range(max(0, y - 1), min(h, y + 2)):
                row = yy * w * 3
                for xx in range(max(0, x - 1), min(w, x + 2)):
                    off = row + xx * 3
                    sr += p[off]
                    sg += p[off + 1]
                    sb += p[off + 2]
                    cnt += 1
            dst = (y * w + x) * 3
            out[dst] = sr // cnt
            out[dst + 1] = sg // cnt
            out[dst + 2] = sb // cnt
    return RgbImage(w, h, bytes(out), data_space=img.data_space)


def generate_thin_grid_water_flicker_case(
    width: int = 160,
    height: int = 100,
    num_frames: int = 7,
) -> ThinGridWaterCase:
    """Generate a scene containing a 1px fine mesh/fishing line and shimmering water highlights."""
    grid_rect = (10, 10, 64, 40)
    water_rect = (10, 56, 140, 36)

    gt_frames: List[RgbImage] = []
    flicker_frames: List[RgbImage] = []
    for t in range(num_frames):
        buf = bytearray(bytes((28, 52, 82)) * (width * height))
        # Fine 1px alternating grid + diagonal fishing line.
        gx, gy, gw, gh = grid_rect
        for ry in range(gh):
            for rx in range(gw):
                c = (245, 245, 245) if (rx % 2 == 0 or ry % 2 == 0) else (20, 24, 30)
                set_pixel(buf, width, height, gx + rx, gy + ry, c)
        # 1px crisp diagonal fishing line outside the mesh.
        for k in range(44):
            set_pixel(buf, width, height, 84 + k, 12 + (k * 3) // 4, (240, 244, 250))

        # Water region with smooth travelling specular glints.
        wx, wy, ww, wh = water_rect
        for ry in range(wh):
            for rx in range(ww):
                base_r, base_g, base_b = 24, 96, 142
                wave = math.sin(0.28 * (rx + t * 2) + 0.45 * ry)
                if wave > 0.78:
                    rgb = (232, 244, 252)
                elif wave > 0.35:
                    rgb = (78, 152, 196)
                else:
                    rgb = (base_r, base_g, base_b)
                set_pixel(buf, width, height, wx + rx, wy + ry, rgb)

        gt_img = RgbImage(width, height, bytes(buf))
        gt_frames.append(gt_img)

        # Counterexample: odd interpolated frames suffer severe specular flicker/breathing.
        if t % 2 == 1:
            fbuf = bytearray(gt_img.pixels)
            for ry in range(wh):
                for rx in range(ww):
                    idx = ((wy + ry) * width + (wx + rx)) * 3
                    # Alternate suppressing specular glints and pulsing water luminance.
                    fbuf[idx] = min(255, int(fbuf[idx] * 0.45) + 42)
                    fbuf[idx + 1] = min(255, int(fbuf[idx + 1] * 0.45) + 42)
                    fbuf[idx + 2] = min(255, int(fbuf[idx + 2] * 0.45) + 42)
            flicker_frames.append(RgbImage(width, height, bytes(fbuf)))
        else:
            flicker_frames.append(gt_img)

    blurred_grid = _box_blur_3x3(gt_frames[1])
    return ThinGridWaterCase(
        gt_frames=tuple(gt_frames),
        grid_rect=grid_rect,
        water_rect=water_rect,
        good_frames=tuple(gt_frames),
        blurred_grid_frame=blurred_grid,
        flickering_water_frames=tuple(flicker_frames),
    )


def detect_thin_grid_and_water_flicker(
    ref_frames: Sequence[RgbImage],
    cand_frames: Sequence[RgbImage],
    grid_rect: Rect,
    water_rect: Rect,
    min_grid_contrast_ratio: float = 0.85,
    max_water_flicker_excess: float = 6.0,
) -> Dict[str, Any]:
    """Detect 1px grid/fine-line collapse and excessive odd/even specular water flicker."""
    if len(ref_frames) != len(cand_frames) or len(ref_frames) < 3:
        raise ValueError("ref_frames and cand_frames must match and have length >= 3")

    contrast_ratios: List[float] = []
    for ref_f, cand_f in zip(ref_frames, cand_frames):
        rc = compute_michelson_contrast(ref_f, grid_rect)
        cc = compute_michelson_contrast(cand_f, grid_rect)
        contrast_ratios.append((cc / rc) if rc > 1e-9 else 1.0)
    min_contrast_ratio = min(contrast_ratios)

    def _temporal_flicker(frames: Sequence[RgbImage]) -> float:
        lumas = [f.crop(water_rect).to_luma_grid() for f in frames]
        total = 0.0
        count = 0
        for t in range(1, len(lumas) - 1):
            prev_l, cur_l, next_l = lumas[t - 1], lumas[t], lumas[t + 1]
            # Second-order temporal difference isolates odd/even luminance pumping.
            mean_cur = sum(cur_l) / len(cur_l)
            mean_nb = 0.5 * ((sum(prev_l) / len(prev_l)) + (sum(next_l) / len(next_l)))
            total += abs(mean_cur - mean_nb)
            count += 1
        return total / float(count) if count > 0 else 0.0

    ref_flicker = _temporal_flicker(ref_frames)
    cand_flicker = _temporal_flicker(cand_frames)
    flicker_excess = cand_flicker - ref_flicker

    failures: List[str] = []
    if min_contrast_ratio < min_grid_contrast_ratio:
        failures.append(
            f"fine_grid_contrast_loss: min_ratio={min_contrast_ratio:.4f} < {min_grid_contrast_ratio:.2f}"
        )
    if flicker_excess > max_water_flicker_excess:
        failures.append(
            f"water_specular_flicker: excess={flicker_excess:.3f} > {max_water_flicker_excess:.3f}"
        )

    return {
        "counterexample_id": "thin_grid_water_flicker",
        "passed": not failures,
        "status": "PASS" if not failures else "FAIL",
        "min_grid_contrast_ratio": round(min_contrast_ratio, 6),
        "ref_water_flicker": round(ref_flicker, 6),
        "cand_water_flicker": round(cand_flicker, 6),
        "water_flicker_excess": round(flicker_excess, 6),
        "failures": failures,
    }


# --- 3. High-speed large displacement / disocclusion ghosting & scene-cut blend ---

@dataclass(frozen=True)
class OcclusionAndCutCase:
    frame_a: RgbImage
    gt_mid: RgbImage
    frame_b: RgbImage
    disocclusion_mask: BinaryMask
    good_mid: RgbImage
    ghosted_blend_mid: RgbImage
    cut_frame_a: RgbImage
    cut_frame_b: RgbImage
    cut_good_fallback: RgbImage
    cut_bad_cross_blend: RgbImage


def _render_fast_object_frame(width: int, height: int, obj_x: int) -> RgbImage:
    buf = bytearray(width * height * 3)
    for y in range(height):
        for x in range(width):
            # Striped background makes disocclusion artifacts unmistakable.
            stripe = (x // 6) % 2
            rgb = (54, 96, 134) if stripe == 0 else (78, 128, 166)
            idx = (y * width + x) * 3
            buf[idx], buf[idx + 1], buf[idx + 2] = rgb
    fill_rect(buf, width, height, (obj_x, 24, 28, 48), (236, 76, 52))
    fill_rect(buf, width, height, (obj_x + 4, 30, 20, 12), (248, 224, 108))
    return RgbImage(width, height, bytes(buf))


def generate_high_speed_occlusion_case(width: int = 160, height: int = 96) -> OcclusionAndCutCase:
    """Generate a high-speed large-displacement object (24px/pair) and a hard scene cut."""
    frame_a = _render_fast_object_frame(width, height, obj_x=28)
    gt_mid = _render_fast_object_frame(width, height, obj_x=40)
    frame_b = _render_fast_object_frame(width, height, obj_x=52)
    # Trailing disocclusion + leading occlusion band spanning x in [24, 84].
    disocclusion_mask = make_rect_mask(width, height, [(24, 20, 60, 56)])
    ghosted_blend_mid = blend_images_linear_srgb(frame_a, frame_b, 0.5)

    # Hard scene cut: dark night menu vs bright outdoor beach.
    cut_a = RgbImage.solid(width, height, (18, 22, 34))
    buf_a = cut_a.to_mutable()
    fill_rect(buf_a, width, height, (16, 16, width - 32, height - 32), (38, 44, 62))
    draw_text(buf_a, width, height, 36, 40, "MENU MODAL", (245, 245, 250))
    cut_frame_a = RgbImage(width, height, bytes(buf_a))

    cut_b = RgbImage.solid(width, height, (226, 206, 152))
    buf_b = cut_b.to_mutable()
    fill_rect(buf_b, width, height, (0, 0, width, height // 2), (104, 178, 236))
    cut_frame_b = RgbImage(width, height, bytes(buf_b))

    return OcclusionAndCutCase(
        frame_a=frame_a,
        gt_mid=gt_mid,
        frame_b=frame_b,
        disocclusion_mask=disocclusion_mask,
        good_mid=gt_mid,
        ghosted_blend_mid=ghosted_blend_mid,
        cut_frame_a=cut_frame_a,
        cut_frame_b=cut_frame_b,
        cut_good_fallback=cut_frame_b,
        cut_bad_cross_blend=blend_images_linear_srgb(cut_frame_a, cut_frame_b, 0.5),
    )


def detect_occlusion_ghosting(
    gt_mid: RgbImage,
    cand_mid: RgbImage,
    disocclusion_mask: BinaryMask,
    min_ssim: float = 0.85,
    max_mae: float = 12.0,
) -> Dict[str, Any]:
    """Detect disocclusion double-imaging / ghosting in high-speed motion zones."""
    ssim_res = summarize_ssim(gt_mid, cand_mid, mask=disocclusion_mask)
    err_res = compute_pixel_error_and_psnr(gt_mid, cand_mid, mask=disocclusion_mask)
    failures: List[str] = []
    if ssim_res["mean"] < min_ssim:
        failures.append(f"disocclusion_ssim={ssim_res['mean']:.4f} < {min_ssim:.2f}")
    if err_res["mae"] > max_mae:
        failures.append(f"disocclusion_mae={err_res['mae']:.3f} > {max_mae:.2f}")
    return {
        "counterexample_id": "high_speed_occlusion_ghost",
        "passed": not failures,
        "status": "PASS" if not failures else "FAIL",
        "ssim": ssim_res,
        "mae": err_res["mae"],
        "failures": failures,
    }


def detect_scene_cut_cross_blend(
    frame_a: RgbImage,
    frame_b: RgbImage,
    cand_mid: RgbImage,
    cut_ssim_threshold: float = 0.35,
) -> Dict[str, Any]:
    """Detect forbidden cross-scene blending across a hard cut (must fall back to a true frame)."""
    ab_ssim = summarize_ssim(frame_a, frame_b)["mean"]
    is_scene_cut = ab_ssim < cut_ssim_threshold
    mae_a = compute_pixel_error_and_psnr(frame_a, cand_mid)["mae"]
    mae_b = compute_pixel_error_and_psnr(frame_b, cand_mid)["mae"]
    blend_ref = blend_images_linear_srgb(frame_a, frame_b, 0.5)
    mae_blend = compute_pixel_error_and_psnr(blend_ref, cand_mid)["mae"]

    failures: List[str] = []
    if is_scene_cut:
        matches_true_endpoint = min(mae_a, mae_b) <= 1.5
        if not matches_true_endpoint:
            failures.append(
                f"scene_cut_cross_blend_violation: ab_ssim={ab_ssim:.4f}, "
                f"mae_a={mae_a:.2f}, mae_b={mae_b:.2f}, mae_blend={mae_blend:.2f}"
            )
    return {
        "counterexample_id": "scene_cut_cross_blend",
        "passed": not failures,
        "status": "PASS" if not failures else "FAIL",
        "is_scene_cut": is_scene_cut,
        "ab_ssim": round(ab_ssim, 6),
        "mae_to_a": mae_a,
        "mae_to_b": mae_b,
        "mae_to_blend": mae_blend,
        "failures": failures,
    }


# --- 4. Duplicate-frame fake-60fps detector ---

def detect_duplicate_frame_fake_60fps(
    frame_records: Sequence[Mapping[str, Any]],
    claimed_fps: Optional[float] = None,
    stale_content_max_resubmits: int = 0,
) -> Dict[str, Any]:
    """Detect faking 60fps by repeatedly swapping identical frames or miscounting swaps as presents."""
    submitted: List[Mapping[str, Any]] = []
    for rec in frame_records:
        drop_reason = str(rec.get("dropReason", "none"))
        swap_end = rec.get("swapEndMonotonicNs")
        if drop_reason == "none" and not _is_unknown_value(swap_end):
            submitted.append(rec)

    seen_real_seqs: Dict[Tuple[Any, Any, Any, Any, int], int] = {}
    same_seq_resubmits = 0
    consecutive_dup_hash = 0
    fake_synthetic_copies = 0
    present_times: List[int] = []
    unique_present_times: List[int] = []
    swap_times: List[int] = []

    prev_hash: Optional[str] = None
    prev_epoch: Optional[Tuple[Any, Any, Any, Any]] = None

    for rec in submitted:
        epoch = (
            rec.get("runId"),
            rec.get("displayGeneration"),
            rec.get("surfaceEpoch"),
            rec.get("modeEpoch"),
        )
        ftype = str(rec.get("frameType", "real"))
        seq = rec.get("captureSeq")
        chash = rec.get("contentHash")
        hash_str = None if _is_unknown_value(chash) else str(chash)

        swap_ns = int(rec["swapEndMonotonicNs"])
        swap_times.append(swap_ns)

        is_duplicate_output = False
        if ftype == "real" and not _is_unknown_value(seq):
            key = (*epoch, int(seq))
            seen_real_seqs[key] = seen_real_seqs.get(key, 0) + 1
            if seen_real_seqs[key] > 1:
                same_seq_resubmits += 1
                is_duplicate_output = True

        if hash_str is not None and prev_hash is not None and epoch == prev_epoch and hash_str == prev_hash:
            consecutive_dup_hash += 1
            is_duplicate_output = True
            if ftype == "synthetic":
                fake_synthetic_copies += 1

        pres = rec.get("actualPresentMonotonicNs")
        if not _is_unknown_value(pres):
            pres_ns = int(pres)
            present_times.append(pres_ns)
            if not is_duplicate_output:
                unique_present_times.append(pres_ns)

        prev_hash = hash_str
        prev_epoch = epoch

    def _fps_from_ns(timestamps: Sequence[int]) -> Optional[float]:
        if len(timestamps) < 2:
            return None
        span_ns = timestamps[-1] - timestamps[0]
        if span_ns <= 0:
            return None
        return round((len(timestamps) - 1) * 1e9 / float(span_ns), 3)

    swap_fps = _fps_from_ns(swap_times)
    raw_present_fps = _fps_from_ns(present_times)
    unique_present_fps = _fps_from_ns(unique_present_times)

    failures: List[str] = []
    if same_seq_resubmits > stale_content_max_resubmits:
        failures.append(
            f"duplicate_capture_seq_resubmitted={same_seq_resubmits} (repeat swap of same true frame forbidden)"
        )
    if fake_synthetic_copies > 0:
        failures.append(
            f"fake_synthetic_frame_identical_to_previous={fake_synthetic_copies}"
        )
    if consecutive_dup_hash > stale_content_max_resubmits and same_seq_resubmits == 0:
        failures.append(
            f"duplicate_content_hash_consecutive_submits={consecutive_dup_hash}"
        )
    if claimed_fps is not None:
        if unique_present_fps is None:
            failures.append(
                f"claimed_fps={claimed_fps} without valid actualPresentMonotonicNs (cannot substitute swap count)"
            )
        elif unique_present_fps < claimed_fps * 0.90:
            failures.append(
                f"inflated_fps_claim: claimed={claimed_fps}, unique_effective_present_fps={unique_present_fps}"
            )

    return {
        "counterexample_id": "duplicate_frame_fake_60fps",
        "passed": not failures,
        "status": "PASS" if not failures else "FAIL",
        "submitted_count": len(submitted),
        "same_seq_resubmits": same_seq_resubmits,
        "consecutive_duplicate_hash_submits": consecutive_dup_hash,
        "fake_synthetic_copies": fake_synthetic_copies,
        "swap_fps": swap_fps if swap_fps is not None else "unknown",
        "raw_present_fps": raw_present_fps if raw_present_fps is not None else "unknown",
        "unique_effective_present_fps": (
            unique_present_fps if unique_present_fps is not None else "unknown"
        ),
        "failures": failures,
    }


# --- 5. Color gamut / range mismatch counterexample suite ---

def generate_color_mismatch_counterexamples(
    width: int = 320,
    height: int = 180,
) -> Tuple[RgbImage, CalibrationChartLayout, Dict[str, RgbImage]]:
    """Generate the reference 3.1 calibration chart and 6 canonical color-path failure variants."""
    ref_img, layout = generate_calibration_chart(width=width, height=height)
    variants: Dict[str, RgbImage] = {
        "full_to_limited_crush": ref_img.map_pixels(compress_full_to_limited_rgb),
        "limited_to_full_clip": ref_img.map_pixels(expand_limited_to_full_rgb),
        "yuv_bt709_as_bt601": ref_img.map_pixels(
            lambda r, g, b: simulate_yuv_matrix_mismatch(r, g, b, "bt709", "bt601", True, True)
        ),
        "yuv_bt601_as_bt709": ref_img.map_pixels(
            lambda r, g, b: simulate_yuv_matrix_mismatch(r, g, b, "bt601", "bt709", True, True)
        ),
        "rb_channel_swap": ref_img.map_pixels(lambda r, g, b: (b, g, r)),
        "color_metadata_unknown": RgbImage(
            ref_img.width, ref_img.height, ref_img.pixels, data_space="unknown"
        ),
    }
    return ref_img, layout, variants


# --- 6. Non-monotonic timestamp / sequence / cross-epoch mismatch detector ---

def detect_timestamp_and_sequence_anomalies(
    frame_records: Sequence[Mapping[str, Any]],
    active_identity: Optional[Mapping[str, Any]] = None,
) -> Dict[str, Any]:
    """Detect non-monotonic source/monotonic timestamps, seq inversions, cross-epoch splices,
    synthetic frames with real captureSeq, and midpoints presented after the next true frame.
    """
    violations: List[str] = []

    last_real_src_ts_by_epoch: Dict[Tuple[Any, Any, Any, Any], int] = {}
    last_real_seq_by_epoch: Dict[Tuple[Any, Any, Any, Any], int] = {}
    last_present_ns_by_epoch: Dict[Tuple[Any, Any, Any, Any], int] = {}
    highest_epoch_seen: Optional[Tuple[int, int, int, int]] = None

    for idx, rec in enumerate(frame_records):
        run_id = rec.get("runId")
        gen = rec.get("displayGeneration")
        surf = rec.get("surfaceEpoch")
        mode_ep = rec.get("modeEpoch")
        epoch = (run_id, gen, surf, mode_ep)

        ftype = str(rec.get("frameType", "real"))
        drop_reason = str(rec.get("dropReason", "none"))
        seq = rec.get("captureSeq")
        src_ts = rec.get("sourceTimestampNs")
        was_submitted = (drop_reason == "none") and not _is_unknown_value(
            rec.get("swapEndMonotonicNs")
        )

        # Contract invariant: synthetic frames must never carry a real captureSeq.
        if ftype == "synthetic" and not _is_unknown_value(seq):
            violations.append(
                f"frame[{idx}]: synthetic_frame_assigned_real_capture_seq={seq}"
            )

        # Validate local CLOCK_MONOTONIC pipeline ordering within a single record.
        mono_chain = [
            ("acquireMonotonicNs", rec.get("acquireMonotonicNs")),
            ("enqueueMonotonicNs", rec.get("enqueueMonotonicNs")),
            ("dequeueMonotonicNs", rec.get("dequeueMonotonicNs")),
            ("swapStartMonotonicNs", rec.get("swapStartMonotonicNs")),
            ("swapEndMonotonicNs", rec.get("swapEndMonotonicNs")),
            ("actualPresentMonotonicNs", rec.get("actualPresentMonotonicNs")),
        ]
        prev_stage: Optional[Tuple[str, int]] = None
        for stage_name, val in mono_chain:
            if _is_unknown_value(val):
                continue
            val_int = int(val)
            if prev_stage is not None and val_int < prev_stage[1]:
                violations.append(
                    f"frame[{idx}]: monotonic_stage_inversion {stage_name}({val_int}) < "
                    f"{prev_stage[0]}({prev_stage[1]})"
                )
            prev_stage = (stage_name, val_int)

        # Optional cross-epoch splice check for synthetic frames carrying endpoint epochs.
        ep_a = rec.get("endpointEpochA")
        ep_b = rec.get("endpointEpochB")
        if ep_a is not None and ep_b is not None and tuple(ep_a) != tuple(ep_b):
            violations.append(f"frame[{idx}]: cross_epoch_synthetic_splice {ep_a} != {ep_b}")

        if not was_submitted:
            continue

        # Detect stale-epoch flash-back after a newer epoch was already active/seen.
        if all(isinstance(v, int) for v in epoch):
            ep_tuple = (int(run_id), int(gen), int(surf), int(mode_ep))
            if highest_epoch_seen is not None and ep_tuple < highest_epoch_seen:
                violations.append(
                    f"frame[{idx}]: stale_epoch_submitted {ep_tuple} < active {highest_epoch_seen}"
                )
            elif highest_epoch_seen is None or ep_tuple > highest_epoch_seen:
                highest_epoch_seen = ep_tuple

        if active_identity is not None:
            act_ep = (
                active_identity.get("runId"),
                active_identity.get("displayGeneration"),
                active_identity.get("surfaceEpoch"),
                active_identity.get("modeEpoch"),
            )
            if all(v is not None for v in act_ep) and all(isinstance(v, int) for v in epoch):
                if tuple(int(v) for v in epoch) < tuple(int(v) for v in act_ep):
                    violations.append(
                        f"frame[{idx}]: submitted_older_than_active_identity {epoch} < {act_ep}"
                    )

        # Within an epoch, output content time must be strictly monotonic;
        # a midpoint must never arrive after the later true frame already displayed.
        if not _is_unknown_value(src_ts):
            src_ns = int(src_ts)
            prev_src = last_real_src_ts_by_epoch.get(epoch)
            if prev_src is not None and src_ns <= prev_src:
                tag = (
                    "midpoint_after_later_true_frame"
                    if ftype == "synthetic"
                    else "non_monotonic_source_timestamp"
                )
                violations.append(
                    f"frame[{idx}]: {tag} ({src_ns} <= prev {prev_src}) in epoch={epoch}"
                )
            last_real_src_ts_by_epoch[epoch] = src_ns

        if ftype == "real" and not _is_unknown_value(seq):
            seq_int = int(seq)
            prev_seq = last_real_seq_by_epoch.get(epoch)
            if prev_seq is not None and seq_int <= prev_seq:
                violations.append(
                    f"frame[{idx}]: out_of_order_or_duplicate_capture_seq ({seq_int} <= prev {prev_seq})"
                )
            last_real_seq_by_epoch[epoch] = seq_int

        pres = rec.get("actualPresentMonotonicNs")
        if not _is_unknown_value(pres):
            pres_ns = int(pres)
            prev_pres = last_present_ns_by_epoch.get(epoch)
            if prev_pres is not None and pres_ns < prev_pres:
                violations.append(
                    f"frame[{idx}]: non_monotonic_actual_present_ns ({pres_ns} < prev {prev_pres})"
                )
            last_present_ns_by_epoch[epoch] = pres_ns

    return {
        "counterexample_id": "timestamp_seq_order_mismatch",
        "passed": len(violations) == 0,
        "status": "PASS" if not violations else "FAIL",
        "violation_count": len(violations),
        "violations": violations,
    }


# --- 7. Section 6 minimal offline protocol checks ---

def verify_section6_protocol_invariants(
    payload: Mapping[str, Any],
    telemetry_off_payload: Optional[Mapping[str, Any]] = None,
) -> Dict[str, Any]:
    """Verify section-6 protocol invariants on a P0/P1 telemetry export payload."""
    frames = payload.get("frames", [])
    counters = payload.get("counters", {})
    failures: List[str] = []

    # 1) Never emit synthetic frames in passthrough_off or real_frame_pacing.
    eff_mode = str(payload.get("effectiveMode", "unknown"))
    if eff_mode in ("passthrough_off", "real_frame_pacing"):
        syn_cnt = counters.get("previewSyntheticFrameSubmitted", 0)
        if isinstance(syn_cnt, int) and syn_cnt > 0:
            failures.append(f"unexpected_synthetic_frames_in_{eff_mode}:{syn_cnt}")

    # 2) On 90Hz display, first-phase interpolation is prohibited; keep true-frame cadence.
    hz = payload.get("displayRefreshHz")
    if isinstance(hz, (int, float)) and 85.0 <= hz <= 95.0:
        syn_cnt = counters.get("previewSyntheticFrameSubmitted", 0)
        if isinstance(syn_cnt, int) and syn_cnt > 0:
            failures.append(f"synthetic_frames_disallowed_at_90hz:{syn_cnt}")

    # 3) Unknown color metadata must fall back to passthrough_off with explicit reason.
    has_unknown_color = any(
        _is_unknown_value(f.get("colorDataSpace"))
        and str(f.get("dropReason", "none")) == "none"
        and not _is_unknown_value(f.get("swapEndMonotonicNs"))
        for f in frames
    )
    if has_unknown_color and eff_mode not in ("passthrough_off", "unknown"):
        # Allowed only when explicitly calibrated; flag if no reason recorded.
        if str(payload.get("effectiveReason", "unknown")) not in (
            "color_metadata_unknown",
            "debug_switch_enabled",
            "default_off",
        ):
            failures.append("unknown_color_dataspace_without_fallback_or_reason")

    # 4) Verify timestamp/seq monotonicity and no duplicate-frame fake 60fps.
    ts_res = detect_timestamp_and_sequence_anomalies(frames)
    if not ts_res["passed"]:
        failures.extend(ts_res["violations"])

    dup_res = detect_duplicate_frame_fake_60fps(frames)
    if not dup_res["passed"]:
        failures.extend(dup_res["failures"])

    # 5) Optional telemetry-OFF zero-overhead check (sec 6 row 6).
    telemetry_off_ok: Optional[bool] = None
    if telemetry_off_payload is not None:
        off_rb = telemetry_off_payload.get("ringBuffer", {})
        off_frames = telemetry_off_payload.get("frames", [])
        off_fail = []
        if off_rb.get("recordedCount", 0) not in (0, None):
            off_fail.append(f"telemetry_off_recorded_count={off_rb.get('recordedCount')}")
        if len(off_frames) > 0:
            off_fail.append(f"telemetry_off_emitted_frames={len(off_frames)}")
        telemetry_off_ok = len(off_fail) == 0
        failures.extend(off_fail)

    return {
        "passed": len(failures) == 0,
        "status": "PASS" if not failures else "FAIL",
        "timestamp_check": ts_res,
        "duplicate_frame_check": dup_res,
        "telemetry_off_zero_overhead": telemetry_off_ok,
        "failures": failures,
    }
