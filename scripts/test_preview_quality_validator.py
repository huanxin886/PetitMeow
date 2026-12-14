#!/usr/bin/env python3
"""Offline unit test suite for scripts/preview_quality_validator.py.

Pure Python 3 stdlib tests verifying:
- W3C CSS Color 4 linear sRGB blend vectors (sec 3.1) and Sharma 2005 CIEDE2000 vectors.
- Lossless PPM/PNG round-trip (including PNG filter types 0-4 and RGBA input).
- Same-frame 0-loss / <=1-code fidelity, PSNR, Wang et al. SSIM, sharpness, oversharpening,
  and 1px fine-line contrast checks.
- All 6 color/gamut/range mismatch counterexamples (must FAIL).
- Static HUD protection mask extraction, HUD ghosting / digit corruption counterexamples.
- Fine 1px grid loss & specular water highlight flicker counterexamples.
- High-speed disocclusion ghosting & scene-cut cross-blending counterexamples.
- 60fps->30fps true-midpoint holdout evaluation & tuning-vs-validation split enforcement.
- Duplicate-frame fake-60fps detector & non-monotonic/out-of-order/cross-epoch/midpoint-late
  timestamp & sequence detectors.
- Frozen P0 JSON Schema v1 & CSV analyzer: strict "unknown" (never 0 backfill), A0/A1/B
  paired formulas, jitter attribution, telemetry-off zero-overhead, and PASS/FAIL/PENDING_DEVICE
  release-gate verdicts.
- CLI end-to-end execution under pwsh -NoProfile.
"""

from __future__ import annotations

import csv
import json
import struct
import subprocess
import sys
import tempfile
import unittest
import zlib
from pathlib import Path
from typing import Any, Dict, List, Optional

SCRIPTS_DIR = Path(__file__).resolve().parent
if str(SCRIPTS_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPTS_DIR))

import preview_quality_validator as pqv  # noqa: E402
from preview_quality import (  # noqa: E402
    color_math,
    counterexamples,
    image_io,
    midpoint_holdout,
    p0_analyzer,
    quality_metrics,
)


def _make_p0_payload(
    *,
    group: str = "A1",
    is_real_device: bool = False,
    device_status: str = "PENDING_DEVICE",
    present_available: bool = True,
    refresh_hz: Optional[float] = 60.0,
    requested_mode: str = "passthrough_off",
    effective_mode: str = "passthrough_off",
    effective_reason: str = "default_off",
    present_jitter_ms: Optional[List[float]] = None,
    source_jitter_ms: Optional[List[float]] = None,
    post_acquire_present_ms: float = 12.0,
    num_frames: int = 30,
    counters_override: Optional[Dict[str, Any]] = None,
    power_metrics: Optional[Dict[str, Any]] = None,
    task_metrics: Optional[Dict[str, Any]] = None,
    frames_override: Optional[List[Dict[str, Any]]] = None,
) -> Dict[str, Any]:
    """Build a schema-v1 P0 telemetry payload matching app/src/main/native/preview_contract.h."""
    base_src_ns = 10_000_000_000
    base_mono_ns = 50_000_000_000
    period_ns = 33_333_333  # 30 fps source

    frames: List[Dict[str, Any]] = []
    if frames_override is not None:
        frames = frames_override
    else:
        for i in range(num_frames):
            src_jit = int((source_jitter_ms[i % len(source_jitter_ms)] if source_jitter_ms else 0.0) * 1e6)
            pres_jit = int((present_jitter_ms[i % len(present_jitter_ms)] if present_jitter_ms else 0.0) * 1e6)
            src_ns = base_src_ns + i * period_ns + src_jit
            acq_ns = base_mono_ns + i * period_ns + src_jit
            enq_ns = acq_ns + 500_000
            deq_ns = enq_ns + 1_000_000
            sw_s = deq_ns + 1_500_000
            sw_e = sw_s + 2_000_000
            pres_ns: Optional[int] = (
                acq_ns + int(post_acquire_present_ms * 1e6) + pres_jit
                if present_available
                else None
            )
            frames.append({
                "runId": 1001,
                "displayGeneration": 1,
                "surfaceEpoch": 1,
                "captureSeq": i + 1,
                "modeEpoch": 1,
                "frameType": "real",
                "sourceTimestampNs": src_ns,
                "acquireMonotonicNs": acq_ns,
                "bgrPublishMonotonicNs": acq_ns + 200_000,
                "enqueueMonotonicNs": enq_ns,
                "dequeueMonotonicNs": deq_ns,
                "targetDeadlineMonotonicNs": acq_ns + int(post_acquire_present_ms * 1e6),
                "swapStartMonotonicNs": sw_s,
                "swapEndMonotonicNs": sw_e,
                "actualPresentMonotonicNs": pres_ns,
                "contentHash": f"frame_hash_{i + 1:04d}",
                "colorDataSpace": "srgb_full",
                "heldImagesAtAcquire": 2,
                "extraHwBufferRefs": 1,
                "dropReason": "none",
                "eglError": 0,
            })

    counters: Dict[str, Any] = {
        "captureCallbacks": len(frames),
        "captureAcquireOk": len(frames),
        "captureAcquireFailed": 0,
        "bgrPublished": len(frames),
        "bgrDeferredMaterialized": 0,
        "previewEnqueued": 0 if group == "A0" else len(frames),
        "previewQueueOverwritten": 0,
        "previewDequeued": 0 if group == "A0" else len(frames),
        "previewRealFrameSubmitted": 0 if group == "A0" else len(frames),
        "previewSyntheticFrameSubmitted": 0,
        "previewDropped": 0,
        "previewMissedDeadline": 0,
        "previewTouchPreempted": 0,
        "previewDrainTimeouts": 0,
        "lateCallbacks": 0,
        "generationMismatches": 0,
        "maxConcurrentHeldImages": 2,
        "extraHardwareBufferRefsPeak": 1,
        "unknownPresentCount": 0 if present_available else len(frames),
        "eglErrors": 0,
        "dropReasons": {"none": len(frames)},
    }
    if counters_override:
        counters.update(counters_override)

    payload: Dict[str, Any] = {
        "schemaVersion": 1,
        "group": group,
        "resolution": {"width": 1280, "height": 720},
        "displayRefreshHz": refresh_hz,
        "requestedMode": requested_mode,
        "effectiveMode": effective_mode,
        "effectiveReason": effective_reason,
        "identity": {
            "runId": 1001,
            "displayGeneration": 1,
            "surfaceEpoch": 1,
            "modeEpoch": 1,
        },
        "clock": {
            "localDomain": "CLOCK_MONOTONIC",
            "sourceDomainCalibrated": False,
            "unit": "ns",
        },
        "deviceProvenance": {
            "isRealDevice": is_real_device,
            "deviceStatus": device_status,
            "presentTimeAvailable": present_available,
            "gpuTimerQueryAvailable": False,
        },
        "counters": counters,
        "ringBuffer": {
            "capacity": 256,
            "recordedCount": len(frames),
            "droppedSamples": 0,
        },
        "frames": frames,
    }
    if power_metrics is not None:
        payload["powerMetrics"] = power_metrics
    if task_metrics is not None:
        payload["taskMetrics"] = task_metrics
    return payload


class ColorMathAndImageIoTests(unittest.TestCase):
    def test_w3c_srgb_and_sharma_2005_ciede2000_reference_vectors(self) -> None:
        res = color_math.verify_color_math_reference_vectors()
        self.assertTrue(res.passed, f"Reference vector failure: {res.failures}")
        self.assertLess(res.srgb_blend_max_abs_err, 0.001)
        self.assertLess(res.ciede2000_max_abs_err, 0.0001)

        # Native sRGB white (255,255,255) maps cleanly to Lab D65 (100, 0, 0).
        l_star, a_star, b_star = color_math.srgb_u8_to_lab_d65(255, 255, 255)
        self.assertAlmostEqual(l_star, 100.0, places=4)
        self.assertAlmostEqual(a_star, 0.0, places=4)
        self.assertAlmostEqual(b_star, 0.0, places=4)

        # Positive candidate blend passes <=1-code tolerance; naive sRGB averaging fails badly.
        good_pairs = [(a, b, exp_u8) for a, b, _n, _u, exp_u8 in color_math.SRGB_LINEAR_BLEND_VECTORS]
        ok_good, err_good, _ = color_math.verify_srgb_blend_sequence(good_pairs)
        self.assertTrue(ok_good)
        self.assertEqual(err_good, 0)

        naive_pairs = [(a, b, int(round(naive))) for a, b, naive, _u, _e in color_math.SRGB_LINEAR_BLEND_VECTORS]
        ok_bad, err_bad, failures = color_math.verify_srgb_blend_sequence(naive_pairs)
        self.assertFalse(ok_bad)
        self.assertGreaterEqual(err_bad, 60)
        self.assertTrue(any("(0,255)" in f for f in failures))

    def test_ppm_and_png_lossless_roundtrip_and_png_filters(self) -> None:
        chart, _layout = image_io.generate_calibration_chart(320, 180)
        with tempfile.TemporaryDirectory() as tmp:
            tmp_dir = Path(tmp)
            ppm_path = tmp_dir / "chart.ppm"
            png_path = tmp_dir / "chart.png"
            image_io.save_ppm(chart, ppm_path)
            image_io.save_png(chart, png_path)
            loaded_ppm = image_io.load_ppm(ppm_path)
            loaded_png = image_io.load_png(png_path)
            self.assertEqual(loaded_ppm.pixels, chart.pixels)
            self.assertEqual(loaded_png.pixels, chart.pixels)

            # Craft an 8-bit RGBA PNG using PNG row filter types 1 (Sub), 2 (Up), 3 (Avg), 4 (Paeth).
            w, h = 4, 4
            rgba_rows = [
                bytes([10, 20, 30, 255, 40, 50, 60, 255, 90, 80, 70, 255, 120, 110, 100, 255]),
                bytes([15, 25, 35, 255, 45, 55, 65, 255, 95, 85, 75, 255, 125, 115, 105, 255]),
                bytes([30, 40, 50, 255, 60, 70, 80, 255, 110, 100, 90, 255, 140, 130, 120, 255]),
                bytes([50, 60, 70, 255, 80, 90, 100, 255, 130, 120, 110, 255, 160, 150, 140, 255]),
            ]
            stride = w * 4
            filtered = bytearray()
            for y, row in enumerate(rgba_rows):
                ftype = y + 1  # 1, 2, 3, 4
                filtered.append(ftype)
                prev = rgba_rows[y - 1] if y > 0 else bytes(stride)
                for i in range(stride):
                    left = row[i - 4] if i >= 4 else 0
                    up = prev[i]
                    ul = prev[i - 4] if i >= 4 else 0
                    if ftype == 1:
                        pred = left
                    elif ftype == 2:
                        pred = up
                    elif ftype == 3:
                        pred = (left + up) >> 1
                    else:
                        pred = image_io._paeth_predictor(left, up, ul)
                    filtered.append((row[i] - pred) & 0xFF)

            ihdr = struct.pack(">IIBBBBB", w, h, 8, 6, 0, 0, 0)
            png_data = (
                b"\x89PNG\r\n\x1a\n"
                + image_io._png_chunk(b"IHDR", ihdr)
                + image_io._png_chunk(b"IDAT", zlib.compress(bytes(filtered)))
                + image_io._png_chunk(b"IEND", b"")
            )
            rgba_png = tmp_dir / "filtered_rgba.png"
            rgba_png.write_bytes(png_data)
            decoded = image_io.load_png(rgba_png)
            expected = image_io.RgbImage.from_rgba_bytes(w, h, b"".join(rgba_rows))
            self.assertEqual(decoded.pixels, expected.pixels)


class TrueFrameFidelityAndColorTests(unittest.TestCase):
    def test_exact_zero_loss_and_1_code_tolerance_boundary(self) -> None:
        ref, layout = image_io.generate_calibration_chart(320, 180)
        exact = quality_metrics.evaluate_true_frame_fidelity(
            ref, ref, layout=layout, require_exact_zero_loss=True
        )
        self.assertTrue(exact["passed"])
        self.assertTrue(exact["pixel_error"]["exact_zero_loss"])
        self.assertTrue(exact["pixel_error"]["psnr_infinite"])
        self.assertIsNone(exact["pixel_error"]["psnr_db"])
        self.assertAlmostEqual(exact["ssim"]["mean"], 1.0, places=6)
        self.assertEqual(exact["delta_e00"]["p95"], 0.0)

        # +1 code rounding perturbation on a mid-tone pixel passes <=1-code fidelity, fails strict 0-loss.
        buf = ref.to_mutable()
        idx = (10 * ref.width + 10) * 3
        buf[idx] = min(255, buf[idx] + 1)
        one_code = image_io.RgbImage(ref.width, ref.height, bytes(buf))

        tol_res = quality_metrics.evaluate_true_frame_fidelity(
            ref, one_code, layout=layout, require_exact_zero_loss=False
        )
        self.assertTrue(tol_res["passed"])
        self.assertEqual(tol_res["pixel_error"]["max_abs_diff"], 1)

        strict_res = quality_metrics.evaluate_true_frame_fidelity(
            ref, one_code, layout=layout, require_exact_zero_loss=True
        )
        self.assertFalse(strict_res["passed"])
        self.assertEqual(strict_res["pixel_error"]["max_error_location"]["x"], 10)
        self.assertEqual(strict_res["pixel_error"]["max_error_location"]["y"], 10)

    def test_all_six_color_range_gamut_counterexamples_detected(self) -> None:
        ref, layout, variants = counterexamples.generate_color_mismatch_counterexamples()

        expected_tags = {
            "full_to_limited_crush": "limited_range_crush_full_to_16_235",
            "limited_to_full_clip": "range_expansion_clip_16_235_to_full",
            "yuv_bt709_as_bt601": "yuv_bt709_decoded_as_bt601",
            "yuv_bt601_as_bt709": "yuv_bt601_decoded_as_bt709",
            "rb_channel_swap": "rb_channel_swap",
            "color_metadata_unknown": "color_metadata_unknown",
        }
        for name, expected_issue in expected_tags.items():
            res = quality_metrics.evaluate_true_frame_fidelity(ref, variants[name], layout=layout)
            self.assertFalse(res["passed"], f"Color counterexample {name} unexpectedly passed")
            self.assertIn(
                expected_issue,
                res["color_range_diagnostics"]["issues"],
                f"Expected issue {expected_issue} for {name}, got {res['color_range_diagnostics']['issues']}",
            )

    def test_blur_and_oversharpening_detection(self) -> None:
        ref, layout = image_io.generate_calibration_chart(320, 180)
        blurred = counterexamples._box_blur_3x3(ref)
        blur_res = quality_metrics.evaluate_true_frame_fidelity(ref, blurred, layout=layout)
        self.assertFalse(blur_res["passed"])
        self.assertTrue(blur_res["sharpness"]["blur_detected"])
        self.assertLess(blur_res["sharpness"]["fine_lines"]["checkerboard"]["retention_ratio"], 0.90)

        # Synthetic oversharpening/ringing: amplify high-frequency 1px checkerboard & stripes via halo.
        # Use a softer smooth gradient + edge reference so aggressive unsharp pushes energy_ratio > 1.20.
        w, h = 128, 96
        base_buf = bytearray(w * h * 3)
        for y in range(h):
            for x in range(w):
                v = 96 + (x // 4) * 2
                if 48 <= x < 80 and 24 <= y < 72:
                    v = 148
                idx = (y * w + x) * 3
                base_buf[idx] = base_buf[idx + 1] = base_buf[idx + 2] = v
        smooth_ref = image_io.RgbImage(w, h, bytes(base_buf))
        sharp_buf = smooth_ref.to_mutable()
        # Add ringing overshoot halo along step edges.
        for y in range(24, 72):
            for x, val in ((47, 40), (48, 235), (79, 235), (80, 40)):
                image_io.set_pixel(sharp_buf, w, h, x, y, (val, val, val))
        oversharpened = image_io.RgbImage(w, h, bytes(sharp_buf))
        sharp_res = quality_metrics.evaluate_true_frame_fidelity(smooth_ref, oversharpened)
        self.assertFalse(sharp_res["passed"])
        self.assertTrue(sharp_res["sharpness"]["oversharpen_detected"])


class CounterexampleSuiteTests(unittest.TestCase):
    def test_static_hud_ghosting_and_auto_mask_and_digit_corruption(self) -> None:
        case = counterexamples.generate_static_hud_ghosting_case()

        # Verify automatic temporal-static + high-contrast HUD mask isolates HUD pixels.
        auto_mask = quality_metrics.build_hud_protection_mask(case.gt_60fps_frames)
        hud_overlap = sum(1 for a, b in zip(auto_mask, case.hud_mask) if a and b)
        self.assertGreater(hud_overlap, 100)

        # Good midpoint passes HUD integrity.
        good_res = counterexamples.detect_static_hud_ghosting(
            case.gt_60fps_frames[1], case.good_midpoints[0].image, case.hud_mask
        )
        self.assertTrue(good_res["passed"])

        # Ghosted HUD midpoint MUST fail.
        bad_res = counterexamples.detect_static_hud_ghosting(
            case.gt_60fps_frames[1], case.ghosted_midpoints[0].image, case.hud_mask
        )
        self.assertFalse(bad_res["passed"])
        self.assertGreater(bad_res["hud_report"]["corrupted_pixel_count"], 0)
        self.assertGreater(bad_res["hud_report"]["ghost_edge_count"], 0)

        # Hallucinated/mutated digit inside HUD box MUST fail.
        digit_buf = case.gt_60fps_frames[1].to_mutable()
        image_io.fill_rect(digit_buf, case.gt_60fps_frames[1].width, case.gt_60fps_frames[1].height, case.hud_rects[0], (18, 22, 28))
        image_io.draw_text(digit_buf, case.gt_60fps_frames[1].width, case.gt_60fps_frames[1].height, 12, 13, "99:99 FPS88", (255, 248, 230))
        digit_mut = image_io.RgbImage(case.gt_60fps_frames[1].width, case.gt_60fps_frames[1].height, bytes(digit_buf))
        digit_res = counterexamples.detect_static_hud_ghosting(
            case.gt_60fps_frames[1], digit_mut, case.hud_mask
        )
        self.assertFalse(digit_res["passed"])

    def test_thin_grid_and_water_highlight_flicker_counterexamples(self) -> None:
        case = counterexamples.generate_thin_grid_water_flicker_case()
        good = counterexamples.detect_thin_grid_and_water_flicker(
            case.gt_frames, case.good_frames, case.grid_rect, case.water_rect
        )
        self.assertTrue(good["passed"])

        blurred_seq = list(case.gt_frames)
        blurred_seq[2] = case.blurred_grid_frame
        blur_fail = counterexamples.detect_thin_grid_and_water_flicker(
            case.gt_frames, blurred_seq, case.grid_rect, case.water_rect
        )
        self.assertFalse(blur_fail["passed"])
        self.assertTrue(any("fine_grid_contrast_loss" in f for f in blur_fail["failures"]))

        flicker_fail = counterexamples.detect_thin_grid_and_water_flicker(
            case.gt_frames, case.flickering_water_frames, case.grid_rect, case.water_rect
        )
        self.assertFalse(flicker_fail["passed"])
        self.assertTrue(any("water_specular_flicker" in f for f in flicker_fail["failures"]))

    def test_high_speed_disocclusion_ghost_and_scene_cut_blend(self) -> None:
        case = counterexamples.generate_high_speed_occlusion_case()

        occ_good = counterexamples.detect_occlusion_ghosting(
            case.gt_mid, case.good_mid, case.disocclusion_mask
        )
        self.assertTrue(occ_good["passed"])

        occ_bad = counterexamples.detect_occlusion_ghosting(
            case.gt_mid, case.ghosted_blend_mid, case.disocclusion_mask
        )
        self.assertFalse(occ_bad["passed"])

        cut_good = counterexamples.detect_scene_cut_cross_blend(
            case.cut_frame_a, case.cut_frame_b, case.cut_good_fallback
        )
        self.assertTrue(cut_good["passed"])
        self.assertTrue(cut_good["is_scene_cut"])

        cut_bad = counterexamples.detect_scene_cut_cross_blend(
            case.cut_frame_a, case.cut_frame_b, case.cut_bad_cross_blend
        )
        self.assertFalse(cut_bad["passed"])
        self.assertTrue(any("scene_cut_cross_blend_violation" in f for f in cut_bad["failures"]))

    def test_midpoint_holdout_and_tuning_sample_rejection(self) -> None:
        case = counterexamples.generate_static_hud_ghosting_case(num_pairs=3)
        masks = [
            {"dynamic_foreground": case.dynamic_mask, "static_hud_text": case.hud_mask}
            for _ in case.good_midpoints
        ]

        # Validation split with clean candidate passes and beats hold + linear blend on dynamic region.
        val_res = midpoint_holdout.evaluate_midpoint_holdout_sequence(
            sequence_id="val_seq_01",
            split_tag="validation",
            gt_60fps_frames=case.gt_60fps_frames,
            candidate_midpoints=case.good_midpoints,
            region_masks_per_midpoint=masks,
            tuning_sequence_ids={"tune_seq_01"},
        )
        self.assertTrue(val_res["passed"], f"Expected PASS, got {val_res['failures']}")
        cand_dyn = val_res["by_method"]["candidate_overall"]["dynamic_foreground"]["ssim_median"]
        hold_dyn = val_res["by_method"]["hold_prev"]["dynamic_foreground"]["ssim_median"]
        blend_dyn = val_res["by_method"]["equal_linear_blend"]["dynamic_foreground"]["ssim_median"]
        self.assertGreater(cand_dyn, hold_dyn)
        self.assertGreater(cand_dyn, blend_dyn)

        # Tuning sample masquerading as acceptance MUST FAIL.
        tune_res = midpoint_holdout.evaluate_midpoint_holdout_sequence(
            sequence_id="tune_seq_01",
            split_tag="tuning",
            gt_60fps_frames=case.gt_60fps_frames,
            candidate_midpoints=case.good_midpoints,
            region_masks_per_midpoint=masks,
        )
        self.assertFalse(tune_res["passed"])
        self.assertTrue(any("invalid_acceptance_split" in f for f in tune_res["failures"]))

        # Validation tag with leaked tuning sequence ID MUST FAIL.
        leak_res = midpoint_holdout.evaluate_midpoint_holdout_sequence(
            sequence_id="tune_seq_01",
            split_tag="validation",
            gt_60fps_frames=case.gt_60fps_frames,
            candidate_midpoints=case.good_midpoints,
            region_masks_per_midpoint=masks,
            tuning_sequence_ids={"tune_seq_01"},
        )
        self.assertFalse(leak_res["passed"])
        self.assertTrue(any("tuning_sample_leakage" in f for f in leak_res["failures"]))

        # Ghosted HUD midpoints MUST FAIL even on validation split.
        ghost_res = midpoint_holdout.evaluate_midpoint_holdout_sequence(
            sequence_id="val_seq_ghost",
            split_tag="validation",
            gt_60fps_frames=case.gt_60fps_frames,
            candidate_midpoints=case.ghosted_midpoints,
            region_masks_per_midpoint=masks,
        )
        self.assertFalse(ghost_res["passed"])
        self.assertGreater(ghost_res["hud_violations"], 0)

    def test_duplicate_frame_fake_60fps_and_timestamp_sequence_detectors(self) -> None:
        # 1) Clean 30fps records pass both detectors.
        clean_payload = _make_p0_payload(num_frames=12, present_available=True)
        dup_ok = counterexamples.detect_duplicate_frame_fake_60fps(
            clean_payload["frames"], claimed_fps=30.0
        )
        ts_ok = counterexamples.detect_timestamp_and_sequence_anomalies(clean_payload["frames"])
        self.assertTrue(dup_ok["passed"], dup_ok["failures"])
        self.assertTrue(ts_ok["passed"], ts_ok["violations"])

        # 2) Same true frame swapped twice to fake 60fps MUST FAIL.
        fake_60_frames: List[Dict[str, Any]] = []
        for i in range(10):
            seq = 1 + (i // 2)
            fake_60_frames.append({
                "runId": 1,
                "displayGeneration": 1,
                "surfaceEpoch": 1,
                "modeEpoch": 1,
                "captureSeq": seq,
                "frameType": "real",
                "sourceTimestampNs": seq * 33_333_333,
                "acquireMonotonicNs": 1_000_000_000 + (i // 2) * 33_333_333,
                "swapStartMonotonicNs": 1_002_000_000 + i * 16_666_666,
                "swapEndMonotonicNs": 1_004_000_000 + i * 16_666_666,
                "actualPresentMonotonicNs": 1_008_000_000 + i * 16_666_666,
                "contentHash": f"h_{seq}",
                "dropReason": "none",
            })
        dup_fail = counterexamples.detect_duplicate_frame_fake_60fps(fake_60_frames, claimed_fps=60.0)
        self.assertFalse(dup_fail["passed"])
        self.assertGreater(dup_fail["same_seq_resubmits"], 0)
        self.assertTrue(any("inflated_fps_claim" in f for f in dup_fail["failures"]))

        # 3) Claiming 60fps when actualPresentMonotonicNs is missing MUST FAIL.
        no_pres = _make_p0_payload(num_frames=10, present_available=False)
        no_pres_fail = counterexamples.detect_duplicate_frame_fake_60fps(
            no_pres["frames"], claimed_fps=30.0
        )
        self.assertFalse(no_pres_fail["passed"])
        self.assertTrue(any("without valid actualPresentMonotonicNs" in f for f in no_pres_fail["failures"]))

        # 4) Synthetic frame with identical hash to previous real frame MUST FAIL.
        fake_syn_frames = [
            {
                "runId": 1, "displayGeneration": 1, "surfaceEpoch": 1, "modeEpoch": 1,
                "captureSeq": 1, "frameType": "real", "sourceTimestampNs": 33_333_333,
                "swapStartMonotonicNs": 10_000_000, "swapEndMonotonicNs": 12_000_000,
                "actualPresentMonotonicNs": 16_666_666, "contentHash": "same_hash", "dropReason": "none",
            },
            {
                "runId": 1, "displayGeneration": 1, "surfaceEpoch": 1, "modeEpoch": 1,
                "captureSeq": None, "frameType": "synthetic", "sourceTimestampNs": 50_000_000,
                "swapStartMonotonicNs": 26_000_000, "swapEndMonotonicNs": 28_000_000,
                "actualPresentMonotonicNs": 33_333_333, "contentHash": "same_hash", "dropReason": "none",
            },
        ]
        syn_dup_fail = counterexamples.detect_duplicate_frame_fake_60fps(fake_syn_frames)
        self.assertFalse(syn_dup_fail["passed"])
        self.assertEqual(syn_dup_fail["fake_synthetic_copies"], 1)

        # 5) Timestamp reversal, synthetic captureSeq misuse, midpoint-after-B, stale epoch, stage inversion.
        anomalous_frames = [
            # Synthetic illegally carrying captureSeq=99
            {
                "runId": 1, "displayGeneration": 2, "surfaceEpoch": 1, "modeEpoch": 1,
                "captureSeq": 99, "frameType": "synthetic", "sourceTimestampNs": 100_000_000,
                "acquireMonotonicNs": 10_000_000, "swapStartMonotonicNs": 15_000_000,
                "swapEndMonotonicNs": 12_000_000,  # stage inversion: swapEnd < swapStart
                "dropReason": "none",
                "endpointEpochA": (1, 1, 1, 1), "endpointEpochB": (1, 2, 1, 1),  # cross-epoch splice
            },
            # True frame B displayed at sourceTimestampNs=200ms
            {
                "runId": 1, "displayGeneration": 2, "surfaceEpoch": 1, "modeEpoch": 1,
                "captureSeq": 5, "frameType": "real", "sourceTimestampNs": 200_000_000,
                "acquireMonotonicNs": 20_000_000, "swapStartMonotonicNs": 21_000_000,
                "swapEndMonotonicNs": 22_000_000, "dropReason": "none",
            },
            # Midpoint AB arriving AFTER B (sourceTimestampNs=150ms < 200ms)
            {
                "runId": 1, "displayGeneration": 2, "surfaceEpoch": 1, "modeEpoch": 1,
                "captureSeq": None, "frameType": "synthetic", "sourceTimestampNs": 150_000_000,
                "acquireMonotonicNs": 30_000_000, "swapStartMonotonicNs": 31_000_000,
                "swapEndMonotonicNs": 32_000_000, "dropReason": "none",
            },
            # Stale generation flash-back (gen=1 submitted after gen=2)
            {
                "runId": 1, "displayGeneration": 1, "surfaceEpoch": 1, "modeEpoch": 1,
                "captureSeq": 2, "frameType": "real", "sourceTimestampNs": 50_000_000,
                "acquireMonotonicNs": 40_000_000, "swapStartMonotonicNs": 41_000_000,
                "swapEndMonotonicNs": 42_000_000, "dropReason": "none",
            },
        ]
        anom_res = counterexamples.detect_timestamp_and_sequence_anomalies(anomalous_frames)
        self.assertFalse(anom_res["passed"])
        joined = "\n".join(anom_res["violations"])
        self.assertIn("synthetic_frame_assigned_real_capture_seq", joined)
        self.assertIn("monotonic_stage_inversion", joined)
        self.assertIn("cross_epoch_synthetic_splice", joined)
        self.assertIn("midpoint_after_later_true_frame", joined)
        self.assertIn("stale_epoch_submitted", joined)


class P0AnalyzerAndReleaseGateTests(unittest.TestCase):
    def test_missing_and_sentinel_fields_report_unknown_never_zero(self) -> None:
        # Payload with missing counters, null/sentinel -1 timestamps, colorDataSpace=0.
        sparse_payload: Dict[str, Any] = {
            "schemaVersion": 1,
            "group": "A1",
            "resolution": {"width": None, "height": -1},
            "displayRefreshHz": None,
            "requestedMode": None,
            "effectiveMode": "passthrough_off",
            "effectiveReason": "default_off",
            "identity": {"runId": 1, "displayGeneration": 1, "surfaceEpoch": 1, "modeEpoch": 1},
            "clock": {"localDomain": "CLOCK_MONOTONIC", "sourceDomainCalibrated": False, "unit": "ns"},
            "deviceProvenance": {
                "isRealDevice": False,
                "deviceStatus": "PENDING_DEVICE",
                "presentTimeAvailable": False,
                "gpuTimerQueryAvailable": False,
            },
            "counters": {
                "captureAcquireOk": 2,
                "maxConcurrentHeldImages": -1,
            },
            "frames": [
                {
                    "runId": 1, "displayGeneration": 1, "surfaceEpoch": 1, "modeEpoch": 1,
                    "captureSeq": 1, "frameType": "real",
                    "sourceTimestampNs": -1,
                    "acquireMonotonicNs": 10_000_000,
                    "swapStartMonotonicNs": 12_000_000,
                    "swapEndMonotonicNs": 14_000_000,
                    "actualPresentMonotonicNs": -1,
                    "colorDataSpace": 0,
                    "dropReason": "none",
                },
                {
                    "runId": 1, "displayGeneration": 1, "surfaceEpoch": 1, "modeEpoch": 1,
                    "captureSeq": 2, "frameType": "real",
                    "sourceTimestampNs": None,
                    "acquireMonotonicNs": 43_333_333,
                    "swapStartMonotonicNs": 45_000_000,
                    "swapEndMonotonicNs": 47_000_000,
                    "actualPresentMonotonicNs": None,
                    "colorDataSpace": "unknown",
                    "dropReason": "none",
                },
            ],
        }
        rep = p0_analyzer.analyze_p0_run(sparse_payload)
        self.assertEqual(rep["resolution"]["width"], "unknown")
        self.assertEqual(rep["resolution"]["height"], "unknown")
        self.assertEqual(rep["display_refresh_hz"], "unknown")
        self.assertEqual(rep["requested_mode"], "unknown")
        self.assertEqual(rep["counters"]["maxConcurrentHeldImages"], "unknown")
        self.assertEqual(rep["counters"]["previewDrainTimeouts"], "unknown")
        # Swap cadence is available, but actual present cadence MUST remain "unknown" (never swapped in!).
        self.assertNotEqual(rep["cadence"]["swap_end_monotonic"]["effective_fps"], "unknown")
        self.assertEqual(rep["cadence"]["actual_present_monotonic"]["effective_fps"], "unknown")
        self.assertEqual(rep["cadence"]["actual_present_monotonic"]["abs_dev_p95_ms"], "unknown")
        self.assertEqual(rep["latency_ms"]["post_acquire_to_present"]["p95_ms"], "unknown")
        self.assertEqual(rep["power_metrics"]["avg_power_w"], "unknown")
        self.assertEqual(rep["task_metrics"]["recognition_effective_fps"], "unknown")
        self.assertEqual(rep["frame_summary"]["unknown_color_dataspace_frame_count"], 2)

    def test_offline_clean_runs_yield_pending_device_never_pass(self) -> None:
        a0 = _make_p0_payload(group="A0", is_real_device=False, device_status="PENDING_DEVICE", present_available=False)
        a1 = _make_p0_payload(group="A1", is_real_device=False, device_status="PENDING_DEVICE", present_available=False)
        b = _make_p0_payload(
            group="B",
            is_real_device=False,
            device_status="PENDING_DEVICE",
            present_available=False,
            requested_mode="real_frame_pacing",
            effective_mode="real_frame_pacing",
            effective_reason="debug_switch_enabled",
        )
        chart, layout = image_io.generate_calibration_chart()
        q_ok = quality_metrics.evaluate_true_frame_fidelity(chart, chart, layout=layout)

        gate = p0_analyzer.compare_p0_groups_and_decide_gate(
            {"A0": a0, "A1": a1, "B": b}, quality_fidelity_report=q_ok
        )
        self.assertEqual(gate["overall_verdict"], "PENDING_DEVICE")
        self.assertEqual(gate["recommended_default_mode"], "passthrough_off")
        self.assertEqual(gate["paired_comparisons"]["B_vs_A1"]["pacing_improvement_pct"], "not_evaluable")

    def test_verified_real_device_pass_and_fail_gates(self) -> None:
        # Verified real-device paired A0/A1/B meeting every section-4 gate threshold -> PASS.
        a0 = _make_p0_payload(
            group="A0",
            is_real_device=True,
            device_status="VERIFIED",
            present_available=False,
            power_metrics={"avgPowerW": 3.00, "energyJPerMin": 180.0, "endBatteryTempC": 36.0, "thermalThrottled": False},
            task_metrics={"recognitionEffectiveFps": 29.8, "recognitionFrameAgeP95Ms": 38.0, "touchFeedbackP95Ms": 40.0, "touchEventLossCount": 0},
        )
        # A1 exhibits 6ms sawtooth present jitter; B smooths it to 1ms (>80% improvement, +8ms < 16.67ms).
        a1 = _make_p0_payload(
            group="A1",
            is_real_device=True,
            device_status="VERIFIED",
            present_available=True,
            present_jitter_ms=[-4.0, 4.0],
            post_acquire_present_ms=12.0,
            power_metrics={"avgPowerW": 3.15, "energyJPerMin": 189.0, "endBatteryTempC": 36.5, "thermalThrottled": False},
            task_metrics={"recognitionEffectiveFps": 29.5, "recognitionFrameAgeP95Ms": 39.0, "touchFeedbackP95Ms": 42.0, "touchEventLossCount": 0},
        )
        b_pass = _make_p0_payload(
            group="B",
            is_real_device=True,
            device_status="VERIFIED",
            present_available=True,
            requested_mode="real_frame_pacing",
            effective_mode="real_frame_pacing",
            effective_reason="debug_switch_enabled",
            present_jitter_ms=[-0.5, 0.5],
            post_acquire_present_ms=19.0,  # +7.0ms <= 16.67ms
            power_metrics={"avgPowerW": 3.20, "energyJPerMin": 192.0, "endBatteryTempC": 36.7, "thermalThrottled": False},  # +1.59% <= 3%
            task_metrics={"recognitionEffectiveFps": 29.3, "recognitionFrameAgeP95Ms": 40.0, "touchFeedbackP95Ms": 45.0, "touchEventLossCount": 0},
        )
        chart, layout = image_io.generate_calibration_chart()
        q_ok = quality_metrics.evaluate_true_frame_fidelity(chart, chart, layout=layout)

        pass_gate = p0_analyzer.compare_p0_groups_and_decide_gate(
            {"A0": a0, "A1": a1, "B": b_pass}, quality_fidelity_report=q_ok
        )
        self.assertEqual(pass_gate["overall_verdict"], "PASS", pass_gate["release_gate_table"])
        self.assertEqual(pass_gate["recommended_default_mode"], "real_frame_pacing")
        self.assertGreaterEqual(pass_gate["paired_comparisons"]["B_vs_A1"]["pacing_improvement_pct"], 20.0)

        # Fail case 1: B has drain timeout or synthetic frame leak -> FAIL.
        b_fail = _make_p0_payload(
            group="B",
            is_real_device=True,
            device_status="VERIFIED",
            present_available=True,
            requested_mode="real_frame_pacing",
            effective_mode="real_frame_pacing",
            effective_reason="debug_switch_enabled",
            present_jitter_ms=[-0.5, 0.5],
            post_acquire_present_ms=19.0,
            counters_override={"previewDrainTimeouts": 1},
            power_metrics={"avgPowerW": 3.20},
            task_metrics={"recognitionEffectiveFps": 29.3, "recognitionFrameAgeP95Ms": 40.0, "touchEventLossCount": 0},
        )
        fail_gate = p0_analyzer.compare_p0_groups_and_decide_gate(
            {"A0": a0, "A1": a1, "B": b_fail}, quality_fidelity_report=q_ok
        )
        self.assertEqual(fail_gate["overall_verdict"], "FAIL")
        self.assertEqual(fail_gate["recommended_default_mode"], "passthrough_off")

        # Fail case 2: B power increases by >3% (e.g., +6.35%) -> FAIL.
        b_power_fail = _make_p0_payload(
            group="B",
            is_real_device=True,
            device_status="VERIFIED",
            present_available=True,
            requested_mode="real_frame_pacing",
            effective_mode="real_frame_pacing",
            effective_reason="debug_switch_enabled",
            present_jitter_ms=[-0.5, 0.5],
            post_acquire_present_ms=19.0,
            power_metrics={"avgPowerW": 3.35},
            task_metrics={"recognitionEffectiveFps": 29.3, "recognitionFrameAgeP95Ms": 40.0, "touchEventLossCount": 0},
        )
        power_gate = p0_analyzer.compare_p0_groups_and_decide_gate(
            {"A0": a0, "A1": a1, "B": b_power_fail}, quality_fidelity_report=q_ok
        )
        self.assertEqual(power_gate["overall_verdict"], "FAIL")

    def test_csv_import_jitter_attribution_and_telemetry_off_check(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            csv_path = Path(tmp) / "p0_a1.csv"
            fields = [
                "runId", "displayGeneration", "surfaceEpoch", "captureSeq", "modeEpoch",
                "frameType", "sourceTimestampNs", "acquireMonotonicNs", "swapStartMonotonicNs",
                "swapEndMonotonicNs", "actualPresentMonotonicNs", "contentHash",
                "colorDataSpace", "dropReason",
            ]
            with csv_path.open("w", encoding="utf-8", newline="") as fh:
                writer = csv.DictWriter(fh, fieldnames=fields)
                writer.writeheader()
                # Source timestamps jitter heavily (+10ms / -10ms) to trigger source_capture_unstable.
                for i in range(10):
                    jit = 10_000_000 if (i % 2 == 1) else 0
                    writer.writerow({
                        "runId": 7,
                        "displayGeneration": 1,
                        "surfaceEpoch": 1,
                        "captureSeq": i + 1,
                        "modeEpoch": 1,
                        "frameType": "real",
                        "sourceTimestampNs": 1_000_000_000 + i * 33_333_333 + jit,
                        "acquireMonotonicNs": 2_000_000_000 + i * 33_333_333 + jit,
                        "swapStartMonotonicNs": 2_002_000_000 + i * 33_333_333 + jit,
                        "swapEndMonotonicNs": 2_014_000_000 + i * 33_333_333 + jit,  # 12ms swap -> backpressure
                        "actualPresentMonotonicNs": "",  # blank -> must become "unknown"
                        "contentHash": f"csv_h_{i}",
                        "colorDataSpace": "srgb_full",
                        "dropReason": "none",
                    })
            loaded = p0_analyzer.load_p0_csv(csv_path, group="A1", display_refresh_hz=60.0)
            rep = p0_analyzer.analyze_p0_run(loaded)
            self.assertEqual(rep["cadence"]["actual_present_monotonic"]["effective_fps"], "unknown")
            self.assertEqual(rep["counters"]["previewDrainTimeouts"], "unknown")
            self.assertTrue(any("source_capture_unstable" in a for a in rep["jitter_attributions"]))
            self.assertTrue(any("swap_backpressure" in a for a in rep["jitter_attributions"]))

        # Section-6 protocol check: telemetry-off must record 0 frames; emitting frames fails.
        on_payload = _make_p0_payload(group="A1", num_frames=5)
        off_clean = _make_p0_payload(group="A1", num_frames=0)
        sec6_ok = counterexamples.verify_section6_protocol_invariants(on_payload, off_clean)
        self.assertTrue(sec6_ok["passed"])
        self.assertTrue(sec6_ok["telemetry_off_zero_overhead"])

        off_leaky = _make_p0_payload(group="A1", num_frames=2)
        sec6_fail = counterexamples.verify_section6_protocol_invariants(on_payload, off_leaky)
        self.assertFalse(sec6_fail["passed"])
        self.assertFalse(sec6_fail["telemetry_off_zero_overhead"])

    def test_section6_minimal_offline_counterexamples_all_six_rows(self) -> None:
        # Row 1: Frame A arrives with no B while ticks continue -> no repeat submit, no midpoint.
        row1_good = _make_p0_payload(
            group="B", requested_mode="real_frame_pacing", effective_mode="real_frame_pacing",
            effective_reason="debug_switch_enabled", num_frames=1,
        )
        self.assertTrue(counterexamples.verify_section6_protocol_invariants(row1_good)["passed"])
        row1_bad = _make_p0_payload(
            group="B", requested_mode="real_frame_pacing", effective_mode="real_frame_pacing",
            effective_reason="debug_switch_enabled",
            frames_override=[
                row1_good["frames"][0],
                {**row1_good["frames"][0], "swapEndMonotonicNs": row1_good["frames"][0]["swapEndMonotonicNs"] + 16_666_666},
            ],
        )
        self.assertFalse(counterexamples.verify_section6_protocol_invariants(row1_bad)["passed"])

        # Row 2: Burst A, B, C before one wakeup -> C wins, A/B dropped queue_overwritten, no backfill.
        burst_good = _make_p0_payload(
            group="B", requested_mode="real_frame_pacing", effective_mode="real_frame_pacing",
            effective_reason="debug_switch_enabled",
            frames_override=[
                {"runId": 1, "displayGeneration": 1, "surfaceEpoch": 1, "modeEpoch": 1, "captureSeq": 1, "frameType": "real", "sourceTimestampNs": 33_000_000, "acquireMonotonicNs": 100_000_000, "dropReason": "queue_overwritten"},
                {"runId": 1, "displayGeneration": 1, "surfaceEpoch": 1, "modeEpoch": 1, "captureSeq": 2, "frameType": "real", "sourceTimestampNs": 66_000_000, "acquireMonotonicNs": 105_000_000, "dropReason": "queue_overwritten"},
                {"runId": 1, "displayGeneration": 1, "surfaceEpoch": 1, "modeEpoch": 1, "captureSeq": 3, "frameType": "real", "sourceTimestampNs": 99_000_000, "acquireMonotonicNs": 110_000_000, "swapStartMonotonicNs": 112_000_000, "swapEndMonotonicNs": 114_000_000, "dropReason": "none", "contentHash": "c3"},
            ],
        )
        self.assertTrue(counterexamples.verify_section6_protocol_invariants(burst_good)["passed"])
        # Counterexample: submitting A (seq=1) AFTER C (seq=3) -> rejected.
        burst_bad_backfill = _make_p0_payload(
            group="B", requested_mode="real_frame_pacing", effective_mode="real_frame_pacing",
            effective_reason="debug_switch_enabled",
            frames_override=[
                burst_good["frames"][2],
                {"runId": 1, "displayGeneration": 1, "surfaceEpoch": 1, "modeEpoch": 1, "captureSeq": 1, "frameType": "real", "sourceTimestampNs": 33_000_000, "acquireMonotonicNs": 100_000_000, "swapStartMonotonicNs": 130_000_000, "swapEndMonotonicNs": 132_000_000, "dropReason": "none", "contentHash": "c1"},
            ],
        )
        self.assertFalse(counterexamples.verify_section6_protocol_invariants(burst_bad_backfill)["passed"])

        # Row 3: 90Hz display prohibits synthetic frames; reconnect increments displayGeneration cleanly.
        hz90_bad = _make_p0_payload(
            group="B", refresh_hz=90.0, requested_mode="real_frame_pacing",
            effective_mode="real_frame_pacing", effective_reason="debug_switch_enabled",
            counters_override={"previewSyntheticFrameSubmitted": 1},
            num_frames=2,
        )
        self.assertFalse(counterexamples.verify_section6_protocol_invariants(hz90_bad)["passed"])

        # Row 4: Touch/blank/stop cancel drops pending wait without flashing stale generation.
        touch_blank_good = _make_p0_payload(
            group="B", requested_mode="real_frame_pacing", effective_mode="passthrough_off",
            effective_reason="touch_preempted",
            frames_override=[
                {"runId": 1, "displayGeneration": 1, "surfaceEpoch": 1, "modeEpoch": 1, "captureSeq": 10, "frameType": "real", "sourceTimestampNs": 330_000_000, "acquireMonotonicNs": 1_000_000_000, "dropReason": "touch_preempt_cancel"},
                {"runId": 1, "displayGeneration": 1, "surfaceEpoch": 2, "modeEpoch": 2, "captureSeq": 11, "frameType": "real", "sourceTimestampNs": 363_000_000, "acquireMonotonicNs": 1_033_000_000, "dropReason": "blank_requested"},
            ],
        )
        self.assertTrue(counterexamples.verify_section6_protocol_invariants(touch_blank_good)["passed"])

        # Row 5: Unknown color metadata falls back to passthrough_off with explicit reason.
        color_unk_good = _make_p0_payload(
            group="A1", requested_mode="real_frame_pacing", effective_mode="passthrough_off",
            effective_reason="color_metadata_unknown", num_frames=2,
        )
        for f in color_unk_good["frames"]:
            f["colorDataSpace"] = "unknown"
        self.assertTrue(counterexamples.verify_section6_protocol_invariants(color_unk_good)["passed"])

        color_unk_bad = _make_p0_payload(
            group="B", requested_mode="real_frame_pacing", effective_mode="real_frame_pacing",
            effective_reason="refresh_rate_unsupported", num_frames=2,
        )
        for f in color_unk_bad["frames"]:
            f["colorDataSpace"] = "unknown"
        self.assertFalse(counterexamples.verify_section6_protocol_invariants(color_unk_bad)["passed"])


class CliEndToEndTests(unittest.TestCase):
    def test_cli_self_check_generate_compare_and_analyze_p0(self) -> None:
        cli_path = SCRIPTS_DIR / "preview_quality_validator.py"

        # 1) self-check exits 0 and reports PASS.
        p1 = subprocess.run(
            [sys.executable, str(cli_path), "self-check"],
            capture_output=True,
            text=True,
            check=False,
        )
        self.assertEqual(p1.returncode, 0, p1.stderr)
        data1 = json.loads(p1.stdout)
        self.assertTrue(data1["passed"])
        self.assertEqual(data1["status"], "PASS")

        with tempfile.TemporaryDirectory() as tmp:
            tmp_dir = Path(tmp)
            ref_png = tmp_dir / "ref.png"
            bad_png = tmp_dir / "bad.png"
            p0_a1 = tmp_dir / "a1.json"

            # 2) generate-chart
            p2 = subprocess.run(
                [sys.executable, str(cli_path), "generate-chart", "--out", str(ref_png)],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(p2.returncode, 0, p2.stderr)
            self.assertTrue(ref_png.exists())

            # 3) compare-frames: identical passes exit 0; range-crushed fails exit 1.
            p3 = subprocess.run(
                [
                    sys.executable, str(cli_path), "compare-frames",
                    "--ref", str(ref_png), "--cand", str(ref_png), "--exact",
                ],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(p3.returncode, 0, p3.stderr)
            self.assertTrue(json.loads(p3.stdout)["pixel_error"]["exact_zero_loss"])

            ref_img = image_io.load_png(ref_png)
            crushed = ref_img.map_pixels(color_math.compress_full_to_limited_rgb)
            image_io.save_png(crushed, bad_png)
            p4 = subprocess.run(
                [
                    sys.executable, str(cli_path), "compare-frames",
                    "--ref", str(ref_png), "--cand", str(bad_png),
                ],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(p4.returncode, 1)
            self.assertFalse(json.loads(p4.stdout)["passed"])

            # 4) analyze-p0: offline run returns PENDING_DEVICE (exit 0 default, exit 2 --strict-pass).
            payload_a1 = _make_p0_payload(group="A1", is_real_device=False)
            payload_a1["counters"]["bufferRemovedEvents"] = 3
            p0_a1.write_text(json.dumps(payload_a1), encoding="utf-8")
            p5 = subprocess.run(
                [sys.executable, str(cli_path), "analyze-p0", "--a1", str(p0_a1)],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(p5.returncode, 0, p5.stderr)
            parsed_p5 = json.loads(p5.stdout)
            self.assertEqual(parsed_p5["overall_verdict"], "PENDING_DEVICE")
            self.assertEqual(parsed_p5["groups"]["A1"]["counters"]["bufferRemovedEvents"], 3)

            # Missing bufferRemovedEvents must normalize to "unknown", never 0.
            payload_missing = _make_p0_payload(group="A1", is_real_device=False)
            payload_missing["counters"].pop("bufferRemovedEvents", None)
            p0_missing = tmp_dir / "a1_missing.json"
            p0_missing.write_text(json.dumps(payload_missing), encoding="utf-8")
            p5b = subprocess.run(
                [sys.executable, str(cli_path), "analyze-p0", "--a1", str(p0_missing)],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(p5b.returncode, 0, p5b.stderr)
            self.assertEqual(
                json.loads(p5b.stdout)["groups"]["A1"]["counters"]["bufferRemovedEvents"],
                "unknown",
            )

            p6 = subprocess.run(
                [sys.executable, str(cli_path), "analyze-p0", "--a1", str(p0_a1), "--strict-pass"],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(p6.returncode, 2)


if __name__ == "__main__":
    unittest.main(verbosity=2)
