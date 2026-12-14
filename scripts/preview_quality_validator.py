#!/usr/bin/env python3
"""Offline preview quality, color, counterexample, and P0 telemetry validator CLI.

Stdlib-only Python 3 entry point aligned with app/src/main/native/preview_contract.h
and PREVIEW_QUALITY_VALIDATION_2026-12-13.md.

Subcommands:
  self-check       Run reference color vectors, calibration fidelity, and counterexample checks.
  generate-chart   Generate a PII-free section-3.1 calibration chart (.png/.ppm) + layout JSON.
  compare-frames   Compare a reference and candidate lossless frame (.png/.ppm).
  analyze-p0       Analyze P0/P1 telemetry JSON (schema v1) or CSV exports for A0/A1/B groups.
"""

from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path
from typing import Any, Dict, List, Optional, Sequence, Tuple

SCRIPTS_DIR = Path(__file__).resolve().parent
if str(SCRIPTS_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPTS_DIR))

from preview_quality import (  # noqa: E402
    color_math,
    counterexamples,
    image_io,
    midpoint_holdout,
    p0_analyzer,
    quality_metrics,
)
from preview_quality.color_math import (  # noqa: E402
    COLOR_SPACE_METADATA,
    SHARMA_2005_CIEDE2000_VECTORS,
    SRGB_LINEAR_BLEND_VECTORS,
    ciede2000,
    delta_e00_srgb_u8,
    linear_blend_srgb_channel,
    verify_color_math_reference_vectors,
)
from preview_quality.counterexamples import (  # noqa: E402
    detect_duplicate_frame_fake_60fps,
    detect_occlusion_ghosting,
    detect_scene_cut_cross_blend,
    detect_static_hud_ghosting,
    detect_thin_grid_and_water_flicker,
    detect_timestamp_and_sequence_anomalies,
    generate_color_mismatch_counterexamples,
    generate_high_speed_occlusion_case,
    generate_static_hud_ghosting_case,
    generate_thin_grid_water_flicker_case,
    verify_section6_protocol_invariants,
)
from preview_quality.image_io import (  # noqa: E402
    CalibrationChartLayout,
    RgbImage,
    generate_calibration_chart,
    load_image,
    save_png,
    save_ppm,
)
from preview_quality.p0_analyzer import (  # noqa: E402
    NOT_EVALUABLE,
    UNKNOWN,
    analyze_p0_run,
    compare_p0_groups_and_decide_gate,
    load_p0_csv,
    load_p0_json,
    load_p0_record,
)
from preview_quality.midpoint_holdout import (  # noqa: E402
    MidpointCandidateFrame,
    evaluate_midpoint_holdout_sequence,
)
from preview_quality.quality_metrics import (  # noqa: E402
    THRESHOLD_VERSION,
    build_hud_protection_mask,
    evaluate_hud_protection,
    evaluate_true_frame_fidelity,
    make_rect_mask,
)


def _parse_rect_arg(raw: str) -> Tuple[int, int, int, int]:
    parts = [p.strip() for p in raw.split(",")]
    if len(parts) != 4:
        raise ValueError(f"Expected rect as x,y,w,h, got: {raw!r}")
    x, y, w, h = (int(p) for p in parts)
    if w <= 0 or h <= 0:
        raise ValueError(f"Rect width/height must be positive: {raw!r}")
    return (x, y, w, h)


def run_offline_self_check() -> Dict[str, Any]:
    """Execute the full built-in offline verification suite (positive PASS + counterexamples FAIL)."""
    checks: Dict[str, Any] = {}
    all_ok = True

    # 1) W3C sRGB linear blend + Sharma 2005 CIEDE2000 reference vectors.
    cm = verify_color_math_reference_vectors()
    checks["color_math_reference_vectors"] = {
        "passed": cm.passed,
        "srgb_blend_max_abs_err": cm.srgb_blend_max_abs_err,
        "ciede2000_max_abs_err": cm.ciede2000_max_abs_err,
        "failures": list(cm.failures),
    }
    all_ok = all_ok and cm.passed

    # 2) Section 3.1 calibration chart exact zero-loss positive + 6 color mismatch counterexamples.
    ref_chart, layout, color_variants = generate_color_mismatch_counterexamples()
    exact_res = evaluate_true_frame_fidelity(
        ref_chart, ref_chart, layout=layout, require_exact_zero_loss=True
    )
    color_ce_results: Dict[str, bool] = {}
    for name, bad_img in color_variants.items():
        res = evaluate_true_frame_fidelity(ref_chart, bad_img, layout=layout)
        # Every counterexample MUST be rejected (passed == False).
        color_ce_results[name] = not res["passed"]
    color_suite_ok = exact_res["passed"] and all(color_ce_results.values())
    checks["calibration_and_color_counterexamples"] = {
        "passed": color_suite_ok,
        "exact_zero_loss_passed": exact_res["passed"],
        "counterexamples_rejected": color_ce_results,
    }
    all_ok = all_ok and color_suite_ok

    # 3) Static HUD ghosting + true midpoint holdout check.
    hud_case = generate_static_hud_ghosting_case()
    hud_good = detect_static_hud_ghosting(
        hud_case.gt_60fps_frames[1], hud_case.good_midpoints[0].image, hud_case.hud_mask
    )
    hud_bad = detect_static_hud_ghosting(
        hud_case.gt_60fps_frames[1], hud_case.ghosted_midpoints[0].image, hud_case.hud_mask
    )
    holdout_masks = [
        {"dynamic_foreground": hud_case.dynamic_mask, "static_hud_text": hud_case.hud_mask}
        for _ in hud_case.good_midpoints
    ]
    holdout_good = evaluate_midpoint_holdout_sequence(
        sequence_id="val_pan_hud_01",
        split_tag="validation",
        gt_60fps_frames=hud_case.gt_60fps_frames,
        candidate_midpoints=hud_case.good_midpoints,
        region_masks_per_midpoint=holdout_masks,
    )
    holdout_tuning_rejected = not evaluate_midpoint_holdout_sequence(
        sequence_id="tune_pan_hud_01",
        split_tag="tuning",
        gt_60fps_frames=hud_case.gt_60fps_frames,
        candidate_midpoints=hud_case.good_midpoints,
        region_masks_per_midpoint=holdout_masks,
    )["passed"]
    hud_ok = (
        hud_good["passed"]
        and (not hud_bad["passed"])
        and holdout_good["passed"]
        and holdout_tuning_rejected
    )
    checks["hud_ghosting_and_midpoint_holdout"] = {
        "passed": hud_ok,
        "positive_hud_passed": hud_good["passed"],
        "ghosted_hud_rejected": not hud_bad["passed"],
        "validation_holdout_passed": holdout_good["passed"],
        "tuning_split_rejected": holdout_tuning_rejected,
    }
    all_ok = all_ok and hud_ok

    # 4) Thin grid & water highlight flicker.
    water_case = generate_thin_grid_water_flicker_case()
    water_good = detect_thin_grid_and_water_flicker(
        water_case.gt_frames, water_case.good_frames, water_case.grid_rect, water_case.water_rect
    )
    blurred_seq = list(water_case.gt_frames)
    blurred_seq[1] = water_case.blurred_grid_frame
    grid_blur_rejected = not detect_thin_grid_and_water_flicker(
        water_case.gt_frames, blurred_seq, water_case.grid_rect, water_case.water_rect
    )["passed"]
    water_flicker_rejected = not detect_thin_grid_and_water_flicker(
        water_case.gt_frames,
        water_case.flickering_water_frames,
        water_case.grid_rect,
        water_case.water_rect,
    )["passed"]
    water_ok = water_good["passed"] and grid_blur_rejected and water_flicker_rejected
    checks["thin_grid_and_water_flicker"] = {
        "passed": water_ok,
        "positive_passed": water_good["passed"],
        "blurred_grid_rejected": grid_blur_rejected,
        "water_flicker_rejected": water_flicker_rejected,
    }
    all_ok = all_ok and water_ok

    # 5) High-speed disocclusion ghosting & scene-cut cross-blending.
    occ_case = generate_high_speed_occlusion_case()
    occ_good = detect_occlusion_ghosting(occ_case.gt_mid, occ_case.good_mid, occ_case.disocclusion_mask)
    occ_bad_rejected = not detect_occlusion_ghosting(
        occ_case.gt_mid, occ_case.ghosted_blend_mid, occ_case.disocclusion_mask
    )["passed"]
    cut_good = detect_scene_cut_cross_blend(
        occ_case.cut_frame_a, occ_case.cut_frame_b, occ_case.cut_good_fallback
    )
    cut_bad_rejected = not detect_scene_cut_cross_blend(
        occ_case.cut_frame_a, occ_case.cut_frame_b, occ_case.cut_bad_cross_blend
    )["passed"]
    occ_ok = occ_good["passed"] and occ_bad_rejected and cut_good["passed"] and cut_bad_rejected
    checks["high_speed_occlusion_and_scene_cut"] = {
        "passed": occ_ok,
        "occlusion_positive_passed": occ_good["passed"],
        "occlusion_ghost_rejected": occ_bad_rejected,
        "scene_cut_fallback_passed": cut_good["passed"],
        "scene_cut_blend_rejected": cut_bad_rejected,
    }
    all_ok = all_ok and occ_ok

    # 6) Duplicate-frame fake-60fps & non-monotonic timestamp / sequence checks.
    fake_60_records = [
        {
            "runId": 1,
            "displayGeneration": 1,
            "surfaceEpoch": 1,
            "modeEpoch": 1,
            "captureSeq": 10 + (i // 2),
            "frameType": "real",
            "sourceTimestampNs": (10 + (i // 2)) * 33_333_333,
            "acquireMonotonicNs": 1_000_000_000 + (i // 2) * 33_333_333,
            "swapStartMonotonicNs": 1_002_000_000 + i * 16_666_666,
            "swapEndMonotonicNs": 1_004_000_000 + i * 16_666_666,
            "actualPresentMonotonicNs": 1_008_000_000 + i * 16_666_666,
            "contentHash": f"hash_{10 + (i // 2)}",
            "dropReason": "none",
        }
        for i in range(6)
    ]
    fake_60_rejected = not detect_duplicate_frame_fake_60fps(fake_60_records, claimed_fps=60.0)["passed"]
    non_mono_rejected = not detect_timestamp_and_sequence_anomalies(fake_60_records)["passed"]
    timing_ok = fake_60_rejected and non_mono_rejected
    checks["duplicate_60fps_and_monotonic_ordering"] = {
        "passed": timing_ok,
        "duplicate_frame_fake_60fps_rejected": fake_60_rejected,
        "duplicate_or_non_monotonic_seq_rejected": non_mono_rejected,
    }
    all_ok = all_ok and timing_ok

    return {
        "threshold_version": THRESHOLD_VERSION,
        "status": "PASS" if all_ok else "FAIL",
        "passed": all_ok,
        "checks": checks,
    }


def _write_json(obj: Any, out_path: Optional[str]) -> None:
    text = json.dumps(obj, indent=2, sort_keys=False) + "\n"
    if out_path:
        p = Path(out_path)
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(text, encoding="utf-8")
    else:
        sys.stdout.write(text)


def main(argv: Optional[Sequence[str]] = None) -> int:
    parser = argparse.ArgumentParser(
        description="Offline preview quality, color, counterexample, and P0 telemetry validator."
    )
    sub = parser.add_subparsers(dest="command", required=True)

    p_self = sub.add_parser("self-check", help="Run built-in offline self-check suite.")
    p_self.add_argument("--out", help="Optional output JSON report path.")

    p_chart = sub.add_parser("generate-chart", help="Generate section-3.1 calibration chart.")
    p_chart.add_argument("--out", required=True, help="Output image path (.png or .ppm).")
    p_chart.add_argument("--layout-out", help="Optional output JSON path for chart ROI layout.")
    p_chart.add_argument("--width", type=int, default=320)
    p_chart.add_argument("--height", type=int, default=180)

    p_cmp = sub.add_parser("compare-frames", help="Compare reference and candidate frames.")
    p_cmp.add_argument("--ref", required=True, help="Reference lossless image (.png/.ppm).")
    p_cmp.add_argument("--cand", required=True, help="Candidate lossless image (.png/.ppm).")
    p_cmp.add_argument("--ref-data-space", default="srgb_full")
    p_cmp.add_argument("--cand-data-space", default="srgb_full")
    p_cmp.add_argument("--exact", action="store_true", help="Require strict 0-code pixel match.")
    p_cmp.add_argument("--max-abs-diff", type=int, default=1)
    p_cmp.add_argument(
        "--hud-rect",
        action="append",
        default=[],
        help="Optional protected HUD rect as x,y,w,h (repeatable).",
    )
    p_cmp.add_argument("--out", help="Optional output JSON report path.")

    p_p0 = sub.add_parser("analyze-p0", help="Analyze P0/P1 telemetry JSON (v1) or CSV files.")
    p_p0.add_argument("--a0", help="Path to A0 (preview off) telemetry JSON or CSV.")
    p_p0.add_argument("--a1", help="Path to A1 (passthrough baseline) telemetry JSON or CSV.")
    p_p0.add_argument("--b", help="Path to B (real-frame pacing) telemetry JSON or CSV.")
    p_p0.add_argument("--quality-report", help="Optional JSON report from compare-frames.")
    p_p0.add_argument(
        "--strict-pass",
        action="store_true",
        help="Exit non-zero unless overall_verdict is strictly PASS (treats PENDING_DEVICE as exit 2).",
    )
    p_p0.add_argument("--out", help="Optional output JSON report path.")

    args = parser.parse_args(argv)

    if args.command == "self-check":
        report = run_offline_self_check()
        _write_json(report, args.out)
        return 0 if report["passed"] else 1

    if args.command == "generate-chart":
        img, layout = generate_calibration_chart(width=args.width, height=args.height)
        out_p = Path(args.out)
        if out_p.suffix.lower() == ".png":
            save_png(img, out_p)
        elif out_p.suffix.lower() == ".ppm":
            save_ppm(img, out_p)
        else:
            raise ValueError(f"Unsupported output extension: {out_p.suffix}")
        summary = {
            "width": layout.width,
            "height": layout.height,
            "content_sha256": img.content_sha256(),
            "gray_ramp_rect": layout.gray_ramp_rect,
            "dark_step_rects": layout.dark_step_rects,
            "bright_step_rects": layout.bright_step_rects,
            "color_patch_rects": [
                {"name": n, "rgb": list(rgb), "rect": list(r)}
                for n, rgb, r in layout.color_patch_rects
            ],
            "fine_lines_h_rect": layout.fine_lines_h_rect,
            "fine_lines_v_rect": layout.fine_lines_v_rect,
            "checkerboard_rect": layout.checkerboard_rect,
            "colored_text_rect": layout.colored_text_rect,
            "translucent_button_rect": layout.translucent_button_rect,
        }
        _write_json(summary, args.layout_out)
        return 0

    if args.command == "compare-frames":
        ref_img = load_image(Path(args.ref), data_space=args.ref_data_space)
        cand_img = load_image(Path(args.cand), data_space=args.cand_data_space)
        hud_mask = None
        if args.hud_rect:
            rects = [_parse_rect_arg(r) for r in args.hud_rect]
            hud_mask = make_rect_mask(ref_img.width, ref_img.height, rects)
        report = evaluate_true_frame_fidelity(
            ref_img,
            cand_img,
            hud_mask=hud_mask,
            require_exact_zero_loss=args.exact,
            max_abs_rgb_diff=args.max_abs_diff,
        )
        _write_json(report, args.out)
        return 0 if report["passed"] else 1

    if args.command == "analyze-p0":
        runs: Dict[str, Dict[str, Any]] = {}
        for grp, path_str in (("A0", args.a0), ("A1", args.a1), ("B", args.b)):
            if path_str:
                runs[grp] = load_p0_record(Path(path_str), group=grp)
        if not runs:
            parser.error("analyze-p0 requires at least one of --a0, --a1, or --b")
        q_rep = (
            json.loads(Path(args.quality_report).read_text(encoding="utf-8"))
            if args.quality_report
            else None
        )
        report = compare_p0_groups_and_decide_gate(runs, quality_fidelity_report=q_rep)
        _write_json(report, args.out)
        verdict = report["overall_verdict"]
        if verdict == "FAIL":
            return 1
        if args.strict_pass and verdict != "PASS":
            return 2
        return 0

    return 1


__all__ = [
    "COLOR_SPACE_METADATA",
    "CalibrationChartLayout",
    "MidpointCandidateFrame",
    "NOT_EVALUABLE",
    "RgbImage",
    "SHARMA_2005_CIEDE2000_VECTORS",
    "SRGB_LINEAR_BLEND_VECTORS",
    "THRESHOLD_VERSION",
    "UNKNOWN",
    "analyze_p0_run",
    "build_hud_protection_mask",
    "ciede2000",
    "color_math",
    "compare_p0_groups_and_decide_gate",
    "counterexamples",
    "delta_e00_srgb_u8",
    "detect_duplicate_frame_fake_60fps",
    "detect_occlusion_ghosting",
    "detect_scene_cut_cross_blend",
    "detect_static_hud_ghosting",
    "detect_thin_grid_and_water_flicker",
    "detect_timestamp_and_sequence_anomalies",
    "evaluate_hud_protection",
    "evaluate_midpoint_holdout_sequence",
    "evaluate_true_frame_fidelity",
    "generate_calibration_chart",
    "generate_color_mismatch_counterexamples",
    "generate_high_speed_occlusion_case",
    "generate_static_hud_ghosting_case",
    "generate_thin_grid_water_flicker_case",
    "image_io",
    "linear_blend_srgb_channel",
    "load_image",
    "load_p0_csv",
    "load_p0_json",
    "load_p0_record",
    "make_rect_mask",
    "midpoint_holdout",
    "p0_analyzer",
    "quality_metrics",
    "run_offline_self_check",
    "save_png",
    "save_ppm",
    "verify_color_math_reference_vectors",
    "verify_section6_protocol_invariants",
]

if __name__ == "__main__":
    raise SystemExit(main())
