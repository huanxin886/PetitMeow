#!/usr/bin/env python3
"""Section 3.2 true-midpoint holdout evaluation for 60fps -> 30fps preview sequences.

Computes one SSIM map per (ground_truth, method_output) pair and aggregates across
all region masks in a single pass, while strictly enforcing tuning-vs-validation split
isolation so tuning samples can never pass acceptance.
"""

from __future__ import annotations

from dataclasses import dataclass
from typing import Any, Dict, List, Mapping, Optional, Sequence, Set, Tuple

from .color_math import linear_blend_srgb_rgb
from .image_io import RgbImage
from .quality_metrics import (
    THRESHOLD_VERSION,
    BinaryMask,
    compute_ssim_map,
    evaluate_hud_protection,
    percentile,
    worst_fraction_mean,
)


@dataclass(frozen=True)
class MidpointCandidateFrame:
    """One candidate midpoint output paired with its ground-truth odd frame index."""

    pair_index: int
    image: RgbImage
    was_generated: bool
    presented: bool = True
    skipped_reason: str = "none"
    timed_out: bool = False


def blend_images_linear_srgb(img_a: RgbImage, img_b: RgbImage, weight_b: float = 0.5) -> RgbImage:
    """Compute reference linear-sRGB midpoint blend between two same-sized images."""
    if img_a.width != img_b.width or img_a.height != img_b.height:
        raise ValueError("Image dimension mismatch in linear blend")
    pa, pb = img_a.pixels, img_b.pixels
    out = bytearray(len(pa))
    for i in range(0, len(pa), 3):
        r, g, b = linear_blend_srgb_rgb(
            (pa[i], pa[i + 1], pa[i + 2]),
            (pb[i], pb[i + 1], pb[i + 2]),
            weight_b,
        )
        out[i] = r
        out[i + 1] = g
        out[i + 2] = b
    return RgbImage(img_a.width, img_a.height, bytes(out), data_space=img_a.data_space)


def _masked_mean_ssim(
    smap: Sequence[float],
    mw: int,
    mh: int,
    half: int,
    img_w: int,
    mask: Optional[BinaryMask],
) -> float:
    if mask is None:
        return sum(smap) / float(len(smap))
    acc = 0.0
    cnt = 0
    for my in range(mh):
        row_off = (my + half) * img_w
        s_off = my * mw
        for mx in range(mw):
            if mask[row_off + mx + half]:
                acc += smap[s_off + mx]
                cnt += 1
    if cnt == 0:
        return sum(smap) / float(len(smap))
    return acc / float(cnt)


def _masked_mae(ref: RgbImage, cand: RgbImage, mask: Optional[BinaryMask]) -> float:
    rp = ref.pixels
    cp = cand.pixels
    n = ref.width * ref.height
    acc = 0
    cnt = 0
    if mask is None:
        for i in range(0, len(rp), 3):
            acc += abs(cp[i] - rp[i]) + abs(cp[i + 1] - rp[i + 1]) + abs(cp[i + 2] - rp[i + 2])
        return acc / float(n * 3)
    for pidx in range(n):
        if mask[pidx]:
            off = pidx * 3
            acc += (
                abs(cp[off] - rp[off])
                + abs(cp[off + 1] - rp[off + 1])
                + abs(cp[off + 2] - rp[off + 2])
            )
            cnt += 1
    return (acc / float(cnt * 3)) if cnt > 0 else 0.0


def evaluate_midpoint_holdout_sequence(
    sequence_id: str,
    split_tag: str,
    gt_60fps_frames: Sequence[RgbImage],
    candidate_midpoints: Sequence[MidpointCandidateFrame],
    region_masks_per_midpoint: Sequence[Mapping[str, BinaryMask]],
    tuning_sequence_ids: Optional[Set[str]] = None,
    require_beat_hold_and_blend: bool = True,
) -> Dict[str, Any]:
    """Evaluate 30->60 interpolation against hidden odd ground-truth frames (sec 3.2).

    Enforces:
    - Tuning samples cannot masquerade as validation acceptance samples.
    - Reports Hold, Equal Linear Blend, Candidate Overall (including fallbacks), and
      Candidate Generated-Only separately for every region mask.
    """
    if len(gt_60fps_frames) < 3 or len(gt_60fps_frames) % 2 == 0:
        raise ValueError("gt_60fps_frames must have odd length >= 3 (even=input, odd=hidden midpoint)")
    pair_count = (len(gt_60fps_frames) - 1) // 2
    if len(candidate_midpoints) != pair_count:
        raise ValueError(
            f"Expected {pair_count} candidate midpoints, got {len(candidate_midpoints)}"
        )
    if len(region_masks_per_midpoint) != pair_count:
        raise ValueError(
            f"Expected {pair_count} region mask maps, got {len(region_masks_per_midpoint)}"
        )

    failures: List[str] = []
    if split_tag != "validation":
        failures.append(f"invalid_acceptance_split:{split_tag} (tuning samples cannot pass acceptance)")
    if tuning_sequence_ids and sequence_id in tuning_sequence_ids:
        failures.append(f"tuning_sample_leakage:{sequence_id}")

    region_names = sorted({k for rmap in region_masks_per_midpoint for k in rmap.keys()})
    if "full_frame" not in region_names:
        region_names.insert(0, "full_frame")

    methods = ("hold_prev", "equal_linear_blend", "candidate_overall", "candidate_generated_only")
    records: Dict[str, Dict[str, List[Tuple[float, float, int]]]] = {
        m: {r: [] for r in region_names} for m in methods
    }

    generated_count = 0
    skipped_count = 0
    timeout_count = 0
    presented_count = 0
    hud_violations = 0

    for k in range(pair_count):
        even_prev = gt_60fps_frames[2 * k]
        gt_mid = gt_60fps_frames[2 * k + 1]
        even_next = gt_60fps_frames[2 * k + 2]
        cand = candidate_midpoints[k]
        blend_img = blend_images_linear_srgb(even_prev, even_next, 0.5)

        if cand.was_generated:
            generated_count += 1
        else:
            skipped_count += 1
        if cand.timed_out:
            timeout_count += 1
        if cand.presented:
            presented_count += 1

        rmap = region_masks_per_midpoint[k]
        if "static_hud_text" in rmap:
            hud_res = evaluate_hud_protection(gt_mid, cand.image, rmap["static_hud_text"])
            if not hud_res["passed"]:
                hud_violations += 1

        eval_imgs = {
            "hold_prev": even_prev,
            "equal_linear_blend": blend_img,
            "candidate_overall": cand.image,
        }
        # Compute SSIM map once per method image and slice across all region masks.
        for mname, img in eval_imgs.items():
            smap, mw, mh, half = compute_ssim_map(gt_mid, img)
            for rname in region_names:
                mask = None if rname == "full_frame" else rmap.get(rname)
                if rname != "full_frame" and (mask is None or not any(mask)):
                    continue
                ss = _masked_mean_ssim(smap, mw, mh, half, gt_mid.width, mask)
                pe = _masked_mae(gt_mid, img, mask)
                records[mname][rname].append((ss, pe, k))
                if mname == "candidate_overall" and cand.was_generated:
                    records["candidate_generated_only"][rname].append((ss, pe, k))

    def _agg(entries: List[Tuple[float, float, int]]) -> Optional[Dict[str, Any]]:
        if not entries:
            return None
        ssims = [e[0] for e in entries]
        maes = [e[1] for e in entries]
        worst_entry = min(entries, key=lambda e: e[0])
        return {
            "sample_count": len(entries),
            "ssim_median": round(percentile(ssims, 0.50), 6),
            "ssim_mean": round(sum(ssims) / float(len(ssims)), 6),
            "ssim_worst_5pct": round(worst_fraction_mean(ssims, 0.05, lower_is_worse=True), 6),
            "mae_median": round(percentile(maes, 0.50), 6),
            "mae_mean": round(sum(maes) / float(len(maes)), 6),
            "mae_worst_5pct": round(worst_fraction_mean(maes, 0.05, lower_is_worse=False), 6),
            "worst_pair_index": worst_entry[2],
            "worst_ssim": round(worst_entry[0], 6),
        }

    summary_by_method: Dict[str, Dict[str, Any]] = {
        m: {r: _agg(records[m][r]) for r in region_names} for m in methods
    }

    if hud_violations > 0:
        failures.append(f"hud_protected_region_violations={hud_violations} (must be 0)")

    if require_beat_hold_and_blend and "dynamic_foreground" in region_names:
        cand_dyn = summary_by_method["candidate_overall"].get("dynamic_foreground")
        hold_dyn = summary_by_method["hold_prev"].get("dynamic_foreground")
        blend_dyn = summary_by_method["equal_linear_blend"].get("dynamic_foreground")
        if cand_dyn and hold_dyn and blend_dyn:
            if cand_dyn["ssim_median"] <= hold_dyn["ssim_median"]:
                failures.append(
                    f"dynamic_ssim_median={cand_dyn['ssim_median']:.4f} <= hold={hold_dyn['ssim_median']:.4f}"
                )
            if cand_dyn["ssim_median"] <= blend_dyn["ssim_median"]:
                failures.append(
                    f"dynamic_ssim_median={cand_dyn['ssim_median']:.4f} <= blend={blend_dyn['ssim_median']:.4f}"
                )

    return {
        "threshold_version": THRESHOLD_VERSION,
        "sequence_id": sequence_id,
        "split_tag": split_tag,
        "status": "PASS" if not failures else "FAIL",
        "passed": not failures,
        "pair_counts": {
            "total_pairs": pair_count,
            "generated_count": generated_count,
            "skipped_or_fallback_count": skipped_count,
            "timeout_count": timeout_count,
            "presented_count": presented_count,
            "fallback_ratio": round(skipped_count / float(pair_count), 6),
        },
        "hud_violations": hud_violations,
        "by_method": summary_by_method,
        "failures": failures,
    }
