#!/usr/bin/env python3
"""Offline P0/P1 telemetry JSON & CSV analyzer aligned with frozen contract v1.

Strictly adheres to preview_contract.h and PREVIEW_QUALITY_VALIDATION_2026-12-13.md:
- Never fabricates 0 for missing, null, or sentinel (-1 / 0 dataspace) fields: emits "unknown".
- Separates capture, unique-content, BGR-publish, real-frame-submit, synthetic-submit,
  and valid actual-present metrics (never substitutes swap timing for display present timing).
- Enforces CLOCK_MONOTONIC domain isolation from uncalibrated sourceTimestampNs.
- Computes paired A0/A1/B comparisons with unified formulas and "not_evaluable" guards.
- Emits release-gate verdicts strictly in {"PASS", "FAIL", "PENDING_DEVICE"} so offline
  or missing-device-metric runs can never be misreported as PASS.
"""

from __future__ import annotations

import csv
import json
import math
from pathlib import Path
from typing import Any, Dict, List, Mapping, Optional, Sequence, Tuple

from .counterexamples import (
    VALID_ACTIVE_MODE_REASONS,
    VALID_DROP_REASONS,
    VALID_PREVIEW_MODES,
    detect_duplicate_frame_fake_60fps,
    detect_timestamp_and_sequence_anomalies,
)
from .quality_metrics import THRESHOLD_VERSION, percentile

UNKNOWN = "unknown"
NOT_EVALUABLE = "not_evaluable"
SCHEMA_VERSION_EXPECTED = 1

# Exact frame record field list from frozen P0 JSON Schema v1 (#678).
FRAME_INT_FIELDS = (
    "runId",
    "displayGeneration",
    "surfaceEpoch",
    "captureSeq",
    "modeEpoch",
    "sourceTimestampNs",
    "acquireMonotonicNs",
    "bgrPublishMonotonicNs",
    "enqueueMonotonicNs",
    "dequeueMonotonicNs",
    "targetDeadlineMonotonicNs",
    "swapStartMonotonicNs",
    "swapEndMonotonicNs",
    "actualPresentMonotonicNs",
    "heldImagesAtAcquire",
    "extraHwBufferRefs",
    "eglError",
)

COUNTER_FIELDS = (
    "captureCallbacks",
    "captureAcquireOk",
    "captureAcquireFailed",
    "bgrPublished",
    "bgrDeferredMaterialized",
    "previewEnqueued",
    "previewQueueOverwritten",
    "previewDequeued",
    "previewRealFrameSubmitted",
    "previewSyntheticFrameSubmitted",
    "previewDropped",
    "previewMissedDeadline",
    "previewTouchPreempted",
    "previewDrainTimeouts",
    "lateCallbacks",
    "generationMismatches",
    "maxConcurrentHeldImages",
    "extraHardwareBufferRefsPeak",
    "unknownPresentCount",
    "eglErrors",
    "bufferRemovedEvents",
)


def _norm_number_or_unknown(value: Any, allow_zero: bool = True, sentinel_negative: bool = True) -> Any:
    """Normalize missing / null / NaN / sentinel-negative values to 'unknown' (never 0)."""
    if value is None or isinstance(value, bool):
        return UNKNOWN
    if isinstance(value, str):
        s = value.strip()
        if not s or s.lower() in ("unknown", "null", "none", "nan"):
            return UNKNOWN
        try:
            num = float(s) if ("." in s or "e" in s.lower()) else int(s)
        except ValueError:
            return UNKNOWN
        value = num
    if isinstance(value, float):
        if not math.isfinite(value):
            return UNKNOWN
    if isinstance(value, (int, float)):
        if sentinel_negative and value < 0:
            return UNKNOWN
        if not allow_zero and value == 0:
            return UNKNOWN
        return value
    return UNKNOWN


def _norm_str_or_unknown(value: Any) -> str:
    if value is None:
        return UNKNOWN
    s = str(value).strip()
    if not s or s.lower() in ("unknown", "null", "none", "0", "adataspace_unknown"):
        return UNKNOWN
    return s


def _norm_counter_or_unknown(counters: Mapping[str, Any], key: str) -> Any:
    if key not in counters:
        return UNKNOWN
    return _norm_number_or_unknown(counters[key], allow_zero=True, sentinel_negative=True)


def load_p0_json(path: Path) -> Dict[str, Any]:
    """Load a frozen P0 telemetry JSON v1 file."""
    data = json.loads(path.read_text(encoding="utf-8"))
    if not isinstance(data, dict):
        raise ValueError(f"Expected JSON object in {path.name}")
    return data


def load_p0_csv(
    path: Path,
    group: str = UNKNOWN,
    resolution: Optional[Tuple[int, int]] = None,
    display_refresh_hz: Optional[float] = None,
    requested_mode: str = UNKNOWN,
    effective_mode: str = UNKNOWN,
    effective_reason: str = UNKNOWN,
    is_real_device: bool = False,
) -> Dict[str, Any]:
    """Load per-frame CSV records matching schema v1 column names into a normalized P0 dict.

    Missing or blank cells remain None -> reported as 'unknown', never backfilled with 0.
    """
    frames: List[Dict[str, Any]] = []
    with path.open("r", encoding="utf-8", newline="") as fh:
        reader = csv.DictReader(fh)
        for row in reader:
            rec: Dict[str, Any] = {}
            for k, raw in row.items():
                if k is None:
                    continue
                val = raw.strip() if isinstance(raw, str) else raw
                if val in ("", None, "null", "None", "unknown", "UNKNOWN"):
                    rec[k] = None
                elif k in FRAME_INT_FIELDS:
                    try:
                        rec[k] = int(val)
                    except ValueError:
                        rec[k] = None
                else:
                    rec[k] = val
            frames.append(rec)

    present_avail = any(
        _norm_number_or_unknown(f.get("actualPresentMonotonicNs")) != UNKNOWN for f in frames
    )
    res_obj = (
        {"width": resolution[0], "height": resolution[1]}
        if resolution is not None
        else {"width": None, "height": None}
    )
    return {
        "schemaVersion": SCHEMA_VERSION_EXPECTED,
        "group": group,
        "resolution": res_obj,
        "displayRefreshHz": display_refresh_hz,
        "requestedMode": requested_mode,
        "effectiveMode": effective_mode,
        "effectiveReason": effective_reason,
        "identity": {
            "runId": frames[0].get("runId") if frames else None,
            "displayGeneration": frames[0].get("displayGeneration") if frames else None,
            "surfaceEpoch": frames[0].get("surfaceEpoch") if frames else None,
            "modeEpoch": frames[0].get("modeEpoch") if frames else None,
        },
        "clock": {
            "localDomain": "CLOCK_MONOTONIC",
            "sourceDomainCalibrated": False,
            "unit": "ns",
        },
        "deviceProvenance": {
            "isRealDevice": is_real_device,
            "deviceStatus": "VERIFIED" if is_real_device else "PENDING_DEVICE",
            "presentTimeAvailable": present_avail,
            "gpuTimerQueryAvailable": False,
        },
        # Counters omitted in raw CSV stay absent -> reported as "unknown", never 0.
        "counters": {},
        "ringBuffer": {
            "capacity": None,
            "recordedCount": len(frames),
            "droppedSamples": None,
        },
        "frames": frames,
    }


def load_p0_record(path: Path, **csv_kwargs: Any) -> Dict[str, Any]:
    suffix = path.suffix.lower()
    if suffix == ".json":
        return load_p0_json(path)
    if suffix == ".csv":
        return load_p0_csv(path, **csv_kwargs)
    raise ValueError(f"Unsupported P0 telemetry file format: {path.suffix} (use .json or .csv)")


def _summarize_intervals_ms(
    timestamps_ns: Sequence[int],
    target_period_ms: Optional[float],
) -> Dict[str, Any]:
    """Compute interval delta P50/P95/P99, |delta - T| deviation stats, >1.5T count, >50ms stalls/min."""
    if len(timestamps_ns) < 2:
        return {
            "sample_count": len(timestamps_ns),
            "interval_count": 0,
            "effective_fps": UNKNOWN,
            "interval_p50_ms": UNKNOWN,
            "interval_p95_ms": UNKNOWN,
            "interval_p99_ms": UNKNOWN,
            "interval_max_ms": UNKNOWN,
            "target_period_ms": round(target_period_ms, 4) if target_period_ms else UNKNOWN,
            "abs_dev_p50_ms": UNKNOWN,
            "abs_dev_p95_ms": UNKNOWN,
            "abs_dev_p99_ms": UNKNOWN,
            "gt_1_5t_count": UNKNOWN,
            "stalls_gt_50ms_count": UNKNOWN,
            "stalls_gt_50ms_per_min": UNKNOWN,
        }

    deltas_ms = [
        (timestamps_ns[i] - timestamps_ns[i - 1]) / 1e6
        for i in range(1, len(timestamps_ns))
        if timestamps_ns[i] > timestamps_ns[i - 1]
    ]
    if not deltas_ms:
        return {
            "sample_count": len(timestamps_ns),
            "interval_count": 0,
            "effective_fps": UNKNOWN,
            "interval_p50_ms": UNKNOWN,
            "interval_p95_ms": UNKNOWN,
            "interval_p99_ms": UNKNOWN,
            "interval_max_ms": UNKNOWN,
            "target_period_ms": round(target_period_ms, 4) if target_period_ms else UNKNOWN,
            "abs_dev_p50_ms": UNKNOWN,
            "abs_dev_p95_ms": UNKNOWN,
            "abs_dev_p99_ms": UNKNOWN,
            "gt_1_5t_count": UNKNOWN,
            "stalls_gt_50ms_count": UNKNOWN,
            "stalls_gt_50ms_per_min": UNKNOWN,
        }

    total_span_s = (timestamps_ns[-1] - timestamps_ns[0]) / 1e9
    eff_fps = round(len(deltas_ms) / total_span_s, 3) if total_span_s > 0 else UNKNOWN
    stalls_gt_50 = sum(1 for d in deltas_ms if d > 50.0)
    stalls_per_min = (
        round(stalls_gt_50 / (total_span_s / 60.0), 3) if total_span_s > 0 else UNKNOWN
    )

    if target_period_ms is not None and target_period_ms > 0:
        devs = [abs(d - target_period_ms) for d in deltas_ms]
        abs_dev_p50: Any = round(percentile(devs, 0.50), 4)
        abs_dev_p95: Any = round(percentile(devs, 0.95), 4)
        abs_dev_p99: Any = round(percentile(devs, 0.99), 4)
        gt_1_5t: Any = sum(1 for d in deltas_ms if d > 1.5 * target_period_ms)
        t_out: Any = round(target_period_ms, 4)
    else:
        abs_dev_p50 = UNKNOWN
        abs_dev_p95 = UNKNOWN
        abs_dev_p99 = UNKNOWN
        gt_1_5t = UNKNOWN
        t_out = UNKNOWN

    return {
        "sample_count": len(timestamps_ns),
        "interval_count": len(deltas_ms),
        "effective_fps": eff_fps,
        "interval_p50_ms": round(percentile(deltas_ms, 0.50), 4),
        "interval_p95_ms": round(percentile(deltas_ms, 0.95), 4),
        "interval_p99_ms": round(percentile(deltas_ms, 0.99), 4),
        "interval_max_ms": round(max(deltas_ms), 4),
        "target_period_ms": t_out,
        "abs_dev_p50_ms": abs_dev_p50,
        "abs_dev_p95_ms": abs_dev_p95,
        "abs_dev_p99_ms": abs_dev_p99,
        "gt_1_5t_count": gt_1_5t,
        "stalls_gt_50ms_count": stalls_gt_50,
        "stalls_gt_50ms_per_min": stalls_per_min,
    }


def _summarize_durations_ms(values_ms: Sequence[float]) -> Dict[str, Any]:
    if not values_ms:
        return {
            "count": 0,
            "p50_ms": UNKNOWN,
            "p95_ms": UNKNOWN,
            "p99_ms": UNKNOWN,
            "max_ms": UNKNOWN,
        }
    return {
        "count": len(values_ms),
        "p50_ms": round(percentile(values_ms, 0.50), 4),
        "p95_ms": round(percentile(values_ms, 0.95), 4),
        "p99_ms": round(percentile(values_ms, 0.99), 4),
        "max_ms": round(max(values_ms), 4),
    }


def analyze_p0_run(
    payload: Mapping[str, Any],
    target_period_ms: Optional[float] = None,
) -> Dict[str, Any]:
    """Analyze one P0/P1 telemetry export (group A0, A1, B, C, or D)."""
    schema_ver = payload.get("schemaVersion")
    schema_warnings: List[str] = []
    if schema_ver != SCHEMA_VERSION_EXPECTED:
        schema_warnings.append(
            f"unexpected_schema_version:{schema_ver} (expected {SCHEMA_VERSION_EXPECTED})"
        )

    group = _norm_str_or_unknown(payload.get("group"))
    res_obj = payload.get("resolution") if isinstance(payload.get("resolution"), Mapping) else {}
    res_w = _norm_number_or_unknown(res_obj.get("width"), allow_zero=False)
    res_h = _norm_number_or_unknown(res_obj.get("height"), allow_zero=False)
    refresh_hz = _norm_number_or_unknown(payload.get("displayRefreshHz"), allow_zero=False)
    refresh_period_ms = round(1000.0 / float(refresh_hz), 4) if refresh_hz != UNKNOWN else UNKNOWN

    req_mode = _norm_str_or_unknown(payload.get("requestedMode"))
    eff_mode = _norm_str_or_unknown(payload.get("effectiveMode"))
    eff_reason = _norm_str_or_unknown(payload.get("effectiveReason"))
    if req_mode != UNKNOWN and req_mode not in VALID_PREVIEW_MODES:
        schema_warnings.append(f"unrecognized_requested_mode:{req_mode}")
    if eff_mode != UNKNOWN and eff_mode not in VALID_PREVIEW_MODES:
        schema_warnings.append(f"unrecognized_effective_mode:{eff_mode}")
    if eff_reason != UNKNOWN and eff_reason not in VALID_ACTIVE_MODE_REASONS:
        schema_warnings.append(f"unrecognized_effective_reason:{eff_reason}")

    clock = payload.get("clock") if isinstance(payload.get("clock"), Mapping) else {}
    local_domain = _norm_str_or_unknown(clock.get("localDomain"))
    source_calibrated = (
        bool(clock["sourceDomainCalibrated"])
        if isinstance(clock.get("sourceDomainCalibrated"), bool)
        else UNKNOWN
    )

    prov = payload.get("deviceProvenance") if isinstance(payload.get("deviceProvenance"), Mapping) else {}
    is_real_device = prov.get("isRealDevice") if isinstance(prov.get("isRealDevice"), bool) else UNKNOWN
    device_status = _norm_str_or_unknown(prov.get("deviceStatus"))
    present_time_avail = (
        prov.get("presentTimeAvailable")
        if isinstance(prov.get("presentTimeAvailable"), bool)
        else UNKNOWN
    )
    gpu_timer_avail = (
        prov.get("gpuTimerQueryAvailable")
        if isinstance(prov.get("gpuTimerQueryAvailable"), bool)
        else UNKNOWN
    )

    raw_counters = payload.get("counters") if isinstance(payload.get("counters"), Mapping) else {}
    norm_counters: Dict[str, Any] = {
        k: _norm_counter_or_unknown(raw_counters, k) for k in COUNTER_FIELDS
    }
    raw_drop_map = raw_counters.get("dropReasons") if isinstance(raw_counters.get("dropReasons"), Mapping) else None
    if raw_drop_map is None:
        norm_counters["dropReasons"] = UNKNOWN
    else:
        clean_drops: Dict[str, Any] = {}
        for dk, dv in raw_drop_map.items():
            if dk not in VALID_DROP_REASONS:
                schema_warnings.append(f"unrecognized_drop_reason:{dk}")
            clean_drops[dk] = _norm_number_or_unknown(dv, allow_zero=True)
        norm_counters["dropReasons"] = clean_drops

    frames = payload.get("frames") if isinstance(payload.get("frames"), list) else []

    # Collect per-stage timestamps within same CLOCK_MONOTONIC domain.
    source_ts_real: List[int] = []
    acquire_ts_real: List[int] = []
    swap_end_ts_unique: List[int] = []
    present_ts_unique: List[int] = []
    swap_durations_ms: List[float] = []
    post_acquire_to_swap_ms: List[float] = []
    post_acquire_to_present_ms: List[float] = []
    queue_wait_ms: List[float] = []
    unique_content_hashes = set()
    unknown_present_in_frames = 0
    unknown_color_in_frames = 0
    seen_real_seqs = set()

    for f in frames:
        if not isinstance(f, Mapping):
            continue
        ftype = _norm_str_or_unknown(f.get("frameType"))
        drop_reason = _norm_str_or_unknown(f.get("dropReason"))
        if drop_reason == UNKNOWN:
            drop_reason = "none"
        seq = _norm_number_or_unknown(f.get("captureSeq"))
        src_ns = _norm_number_or_unknown(f.get("sourceTimestampNs"))
        acq_ns = _norm_number_or_unknown(f.get("acquireMonotonicNs"))
        enq_ns = _norm_number_or_unknown(f.get("enqueueMonotonicNs"))
        deq_ns = _norm_number_or_unknown(f.get("dequeueMonotonicNs"))
        sw_s = _norm_number_or_unknown(f.get("swapStartMonotonicNs"))
        sw_e = _norm_number_or_unknown(f.get("swapEndMonotonicNs"))
        pres_ns = _norm_number_or_unknown(f.get("actualPresentMonotonicNs"))
        chash = _norm_str_or_unknown(f.get("contentHash"))
        cspace = _norm_str_or_unknown(f.get("colorDataSpace"))

        if chash != UNKNOWN:
            unique_content_hashes.add(chash)
        if cspace == UNKNOWN:
            unknown_color_in_frames += 1

        if ftype == "real":
            if src_ns != UNKNOWN:
                source_ts_real.append(int(src_ns))
            if acq_ns != UNKNOWN:
                acquire_ts_real.append(int(acq_ns))

        if enq_ns != UNKNOWN and deq_ns != UNKNOWN and int(deq_ns) >= int(enq_ns):
            queue_wait_ms.append((int(deq_ns) - int(enq_ns)) / 1e6)

        is_submitted = (drop_reason == "none") and (sw_e != UNKNOWN)
        if is_submitted:
            if sw_s != UNKNOWN and int(sw_e) >= int(sw_s):
                swap_durations_ms.append((int(sw_e) - int(sw_s)) / 1e6)
            if acq_ns != UNKNOWN and int(sw_e) >= int(acq_ns):
                post_acquire_to_swap_ms.append((int(sw_e) - int(acq_ns)) / 1e6)

            is_new_unique = True
            if ftype == "real" and seq != UNKNOWN:
                key = (
                    f.get("runId"),
                    f.get("displayGeneration"),
                    f.get("surfaceEpoch"),
                    int(seq),
                )
                if key in seen_real_seqs:
                    is_new_unique = False
                else:
                    seen_real_seqs.add(key)

            if is_new_unique:
                swap_end_ts_unique.append(int(sw_e))

            if pres_ns != UNKNOWN:
                if is_new_unique:
                    present_ts_unique.append(int(pres_ns))
                if acq_ns != UNKNOWN and int(pres_ns) >= int(acq_ns):
                    post_acquire_to_present_ms.append((int(pres_ns) - int(acq_ns)) / 1e6)
            else:
                unknown_present_in_frames += 1

    # Infer uniform target period T if caller did not supply one:
    # snap median source interval to integer multiple of display refresh period when known.
    inferred_target_ms = target_period_ms
    if inferred_target_ms is None and len(source_ts_real) >= 2:
        src_deltas = [
            (source_ts_real[i] - source_ts_real[i - 1]) / 1e6
            for i in range(1, len(source_ts_real))
            if source_ts_real[i] > source_ts_real[i - 1]
        ]
        if src_deltas:
            med_src = percentile(src_deltas, 0.50)
            if refresh_period_ms != UNKNOWN:
                mult = max(1, int(round(med_src / float(refresh_period_ms))))
                inferred_target_ms = mult * float(refresh_period_ms)
            else:
                inferred_target_ms = med_src

    source_cadence = _summarize_intervals_ms(source_ts_real, inferred_target_ms)
    acquire_cadence = _summarize_intervals_ms(acquire_ts_real, inferred_target_ms)
    swap_cadence = _summarize_intervals_ms(swap_end_ts_unique, inferred_target_ms)
    present_cadence = _summarize_intervals_ms(present_ts_unique, inferred_target_ms)

    # Contract & integrity anomaly checks on the recorded frames.
    ts_check = detect_timestamp_and_sequence_anomalies(frames)
    dup_check = detect_duplicate_frame_fake_60fps(frames)

    # Optional external device metrics (strictly "unknown" when omitted).
    power_raw = payload.get("powerMetrics") if isinstance(payload.get("powerMetrics"), Mapping) else {}
    power_metrics = {
        "avg_power_w": _norm_number_or_unknown(power_raw.get("avgPowerW"), allow_zero=False),
        "energy_j_per_min": _norm_number_or_unknown(power_raw.get("energyJPerMin"), allow_zero=False),
        "end_battery_temp_c": _norm_number_or_unknown(power_raw.get("endBatteryTempC"), allow_zero=True),
        "thermal_throttled": (
            power_raw["thermalThrottled"]
            if isinstance(power_raw.get("thermalThrottled"), bool)
            else UNKNOWN
        ),
        "measurement_error_pct": _norm_number_or_unknown(
            power_raw.get("measurementErrorPct"), allow_zero=True
        ),
    }
    task_raw = payload.get("taskMetrics") if isinstance(payload.get("taskMetrics"), Mapping) else {}
    task_metrics = {
        "recognition_effective_fps": _norm_number_or_unknown(
            task_raw.get("recognitionEffectiveFps"), allow_zero=False
        ),
        "recognition_frame_age_p95_ms": _norm_number_or_unknown(
            task_raw.get("recognitionFrameAgeP95Ms"), allow_zero=True
        ),
        "touch_feedback_p95_ms": _norm_number_or_unknown(
            task_raw.get("touchFeedbackP95Ms"), allow_zero=True
        ),
        "touch_event_loss_count": _norm_number_or_unknown(
            task_raw.get("touchEventLossCount"), allow_zero=True
        ),
    }
    gpu_raw = payload.get("gpuMetrics") if isinstance(payload.get("gpuMetrics"), Mapping) else {}
    gpu_metrics = {
        "extra_gpu_time_per_source_cycle_p95_ms": _norm_number_or_unknown(
            gpu_raw.get("extraGpuTimePerSourceCycleP95Ms"), allow_zero=True
        ),
        "disjoint_query_count": _norm_number_or_unknown(
            gpu_raw.get("disjointQueryCount"), allow_zero=True
        ),
    }

    # Jitter attribution logic (distinguishes source instability vs preview/swap vs lifetime issues).
    attributions: List[str] = []
    hard_failures: List[str] = []

    if not ts_check["passed"]:
        hard_failures.extend(ts_check["violations"])
        attributions.append("timestamp_or_sequence_violation")
    if not dup_check["passed"]:
        hard_failures.extend(dup_check["failures"])
        attributions.append("duplicate_frame_submission_violation")

    syn_sub = norm_counters["previewSyntheticFrameSubmitted"]
    if eff_mode in ("passthrough_off", "real_frame_pacing") and isinstance(syn_sub, int) and syn_sub > 0:
        hard_failures.append(f"synthetic_frame_leak_in_{eff_mode}:{syn_sub}")
        attributions.append("synthetic_frame_leak")

    drain_to = norm_counters["previewDrainTimeouts"]
    if isinstance(drain_to, int) and drain_to > 0:
        hard_failures.append(f"preview_drain_timeouts={drain_to} (must be 0)")
        attributions.append("drain_timeout")

    egl_errs = norm_counters["eglErrors"]
    if isinstance(egl_errs, int) and egl_errs > 0:
        hard_failures.append(f"egl_errors={egl_errs} (must be 0)")
        attributions.append("egl_error")

    max_held = norm_counters["maxConcurrentHeldImages"]
    if isinstance(max_held, int) and max_held >= 4:
        attributions.append(f"high_concurrent_held_images:{max_held}_of_5")

    acq_ok = norm_counters["captureAcquireOk"]
    q_over = norm_counters["previewQueueOverwritten"]
    if isinstance(acq_ok, int) and acq_ok > 0 and isinstance(q_over, int) and (q_over / float(acq_ok)) >= 0.05:
        attributions.append("queue_overwrite_burst")

    src_dev = source_cadence["abs_dev_p95_ms"]
    if isinstance(src_dev, (int, float)) and src_dev >= 5.0:
        attributions.append(f"source_capture_unstable:p95_dev={src_dev}ms")

    pres_dev = present_cadence["abs_dev_p95_ms"]
    if isinstance(pres_dev, (int, float)) and isinstance(src_dev, (int, float)):
        if pres_dev > src_dev + 3.0 and pres_dev >= 4.0:
            attributions.append(f"preview_delivery_or_present_jitter:p95_dev={pres_dev}ms")
    elif present_cadence["interval_count"] == 0 and group != "A0":
        attributions.append("actual_present_timestamp_unavailable")

    sw_p95 = _summarize_durations_ms(swap_durations_ms)["p95_ms"]
    if isinstance(sw_p95, (int, float)) and sw_p95 >= 8.0:
        attributions.append(f"swap_backpressure:p95={sw_p95}ms")

    if not attributions and not hard_failures:
        if isinstance(pres_dev, (int, float)) and pres_dev <= 1.5:
            attributions.append("cadence_stable")
        else:
            attributions.append("offline_or_partial_telemetry_only")

    return {
        "threshold_version": THRESHOLD_VERSION,
        "schema_version": schema_ver if schema_ver is not None else UNKNOWN,
        "schema_warnings": schema_warnings,
        "group": group,
        "resolution": {"width": res_w, "height": res_h},
        "display_refresh_hz": refresh_hz,
        "display_refresh_period_ms": refresh_period_ms,
        "requested_mode": req_mode,
        "effective_mode": eff_mode,
        "effective_reason": eff_reason,
        "clock": {
            "local_domain": local_domain,
            "source_domain_calibrated": source_calibrated,
            "unit": _norm_str_or_unknown(clock.get("unit")),
        },
        "device_provenance": {
            "is_real_device": is_real_device,
            "device_status": device_status,
            "present_time_available": present_time_avail,
            "gpu_timer_query_available": gpu_timer_avail,
        },
        "counters": norm_counters,
        "frame_summary": {
            "recorded_frame_count": len(frames),
            "unique_content_hash_count": len(unique_content_hashes) if unique_content_hashes else UNKNOWN,
            "unknown_present_frame_count": unknown_present_in_frames,
            "unknown_color_dataspace_frame_count": unknown_color_in_frames,
        },
        "cadence": {
            "source_timestamp_domain": source_cadence,
            "acquire_monotonic": acquire_cadence,
            "swap_end_monotonic": swap_cadence,
            "actual_present_monotonic": present_cadence,
        },
        "latency_ms": {
            "queue_wait": _summarize_durations_ms(queue_wait_ms),
            "swap_call": _summarize_durations_ms(swap_durations_ms),
            "post_acquire_to_swap": _summarize_durations_ms(post_acquire_to_swap_ms),
            "post_acquire_to_present": _summarize_durations_ms(post_acquire_to_present_ms),
        },
        "power_metrics": power_metrics,
        "task_metrics": task_metrics,
        "gpu_metrics": gpu_metrics,
        "integrity_checks": {
            "timestamp_and_sequence": ts_check,
            "duplicate_frame_fake_60fps": dup_check,
        },
        "jitter_attributions": attributions,
        "hard_failures": hard_failures,
    }


def _paired_pct_change(
    base: Any,
    cand: Any,
    formula: str,
) -> Tuple[Any, Optional[str]]:
    """Compute paired percentage change with strict 'not_evaluable' guard on zero/unknown inputs."""
    if not isinstance(base, (int, float)) or not isinstance(cand, (int, float)):
        return NOT_EVALUABLE, "missing_or_unknown_input"
    if base == 0:
        return NOT_EVALUABLE, "zero_denominator"
    if formula == "drop_rate":
        return round(((base - cand) / float(base)) * 100.0, 4), None
    if formula == "increase_rate":
        return round(((cand - base) / float(base)) * 100.0, 4), None
    raise ValueError(f"Unknown formula: {formula}")


def compare_p0_groups_and_decide_gate(
    runs_by_group: Mapping[str, Mapping[str, Any]],
    quality_fidelity_report: Optional[Mapping[str, Any]] = None,
) -> Dict[str, Any]:
    """Compare paired A0 / A1 / B P0 runs and produce section-6 release-gate verdicts.

    Verdict domain is strictly: "PASS" | "FAIL" | "PENDING_DEVICE".
    Offline or incomplete real-device evidence can NEVER yield "PASS".
    """
    analyzed: Dict[str, Dict[str, Any]] = {
        grp: analyze_p0_run(payload) for grp, payload in runs_by_group.items()
    }
    a0 = analyzed.get("A0")
    a1 = analyzed.get("A1")
    b = analyzed.get("B")

    global_hard_failures: List[str] = []
    for grp, rep in analyzed.items():
        for fail in rep["hard_failures"]:
            global_hard_failures.append(f"{grp}:{fail}")

    if quality_fidelity_report is not None and not quality_fidelity_report.get("passed", False):
        for fail in quality_fidelity_report.get("failures", ["quality_fidelity_failed"]):
            global_hard_failures.append(f"quality:{fail}")

    def _is_verified_device(rep: Optional[Dict[str, Any]]) -> bool:
        if rep is None:
            return False
        prov = rep["device_provenance"]
        return prov["is_real_device"] is True and prov["device_status"] == "VERIFIED"

    # --- Gate 1: Baseline A0 vs A1 ---
    gate_baseline_reasons: List[str] = []
    a0_a1_comp: Dict[str, Any] = {}
    if a0 is None or a1 is None:
        gate_baseline_verdict = "PENDING_DEVICE"
        gate_baseline_reasons.append("missing_A0_or_A1_group_data")
    else:
        a1_hard = a0["hard_failures"] + a1["hard_failures"]
        thr_drop, thr_reason = _paired_pct_change(
            a0["task_metrics"]["recognition_effective_fps"],
            a1["task_metrics"]["recognition_effective_fps"],
            "drop_rate",
        )
        pwr_inc, pwr_reason = _paired_pct_change(
            a0["power_metrics"]["avg_power_w"],
            a1["power_metrics"]["avg_power_w"],
            "increase_rate",
        )
        a0_a1_comp = {
            "recognition_throughput_drop_pct": thr_drop,
            "recognition_throughput_reason": thr_reason,
            "power_increase_pct": pwr_inc,
            "power_increase_reason": pwr_reason,
        }
        if a1_hard:
            gate_baseline_verdict = "FAIL"
            gate_baseline_reasons.extend(a1_hard)
        elif not (_is_verified_device(a0) and _is_verified_device(a1)):
            gate_baseline_verdict = "PENDING_DEVICE"
            gate_baseline_reasons.append("real_device_A0_A1_measurement_required")
        elif thr_drop == NOT_EVALUABLE or pwr_inc == NOT_EVALUABLE:
            gate_baseline_verdict = "PENDING_DEVICE"
            gate_baseline_reasons.append("missing_device_power_or_recognition_metrics")
        else:
            gate_baseline_verdict = "PASS"

    # --- Gate 2: P1 Real-Frame Pacing (B vs A1) ---
    gate_pacing_reasons: List[str] = []
    b_vs_a1_comp: Dict[str, Any] = {}
    if a1 is None or b is None:
        gate_pacing_verdict = "PENDING_DEVICE"
        gate_pacing_reasons.append("missing_A1_or_B_group_data")
    else:
        a1_dev = a1["cadence"]["actual_present_monotonic"]["abs_dev_p95_ms"]
        b_dev = b["cadence"]["actual_present_monotonic"]["abs_dev_p95_ms"]
        pacing_imp, pacing_reason = _paired_pct_change(a1_dev, b_dev, "drop_rate")

        a1_lat = a1["latency_ms"]["post_acquire_to_present"]["p95_ms"]
        b_lat = b["latency_ms"]["post_acquire_to_present"]["p95_ms"]
        if isinstance(a1_lat, (int, float)) and isinstance(b_lat, (int, float)):
            lat_delta_ms: Any = round(b_lat - a1_lat, 4)
        else:
            lat_delta_ms = NOT_EVALUABLE

        thr_drop, thr_reason = _paired_pct_change(
            a1["task_metrics"]["recognition_effective_fps"],
            b["task_metrics"]["recognition_effective_fps"],
            "drop_rate",
        )
        pwr_inc, pwr_reason = _paired_pct_change(
            a1["power_metrics"]["avg_power_w"],
            b["power_metrics"]["avg_power_w"],
            "increase_rate",
        )
        a1_age = a1["task_metrics"]["recognition_frame_age_p95_ms"]
        b_age = b["task_metrics"]["recognition_frame_age_p95_ms"]
        age_delta_ms: Any = (
            round(b_age - a1_age, 4)
            if isinstance(a1_age, (int, float)) and isinstance(b_age, (int, float))
            else NOT_EVALUABLE
        )

        ref_period = b["display_refresh_period_ms"]
        b_vs_a1_comp = {
            "a1_present_dev_p95_ms": a1_dev,
            "b_present_dev_p95_ms": b_dev,
            "pacing_improvement_pct": pacing_imp,
            "pacing_improvement_reason": pacing_reason,
            "post_acquire_latency_p95_delta_ms": lat_delta_ms,
            "display_refresh_period_ms": ref_period,
            "recognition_throughput_drop_pct": thr_drop,
            "recognition_throughput_reason": thr_reason,
            "recognition_frame_age_p95_delta_ms": age_delta_ms,
            "power_increase_pct": pwr_inc,
            "power_increase_reason": pwr_reason,
        }

        b_hard_fails: List[str] = list(b["hard_failures"])
        if isinstance(pacing_imp, (int, float)) and pacing_imp < 20.0:
            b_hard_fails.append(f"pacing_improvement_pct={pacing_imp}% < 20.0%")
        if (
            isinstance(lat_delta_ms, (int, float))
            and isinstance(ref_period, (int, float))
            and lat_delta_ms > ref_period
        ):
            b_hard_fails.append(
                f"post_acquire_latency_delta={lat_delta_ms}ms > 1_refresh_period({ref_period}ms)"
            )
        if isinstance(thr_drop, (int, float)) and thr_drop > 2.0:
            b_hard_fails.append(f"recognition_throughput_drop={thr_drop}% > 2.0%")
        if isinstance(age_delta_ms, (int, float)) and age_delta_ms > 5.0:
            b_hard_fails.append(f"recognition_frame_age_delta={age_delta_ms}ms > 5.0ms")
        if isinstance(pwr_inc, (int, float)) and pwr_inc > 3.0:
            b_hard_fails.append(f"b_power_increase={pwr_inc}% > 3.0%")

        touch_loss = b["task_metrics"]["touch_event_loss_count"]
        if isinstance(touch_loss, int) and touch_loss > 0:
            b_hard_fails.append(f"touch_event_loss_count={touch_loss} > 0")

        if b_hard_fails:
            gate_pacing_verdict = "FAIL"
            gate_pacing_reasons.extend(b_hard_fails)
        elif not (_is_verified_device(a1) and _is_verified_device(b)):
            gate_pacing_verdict = "PENDING_DEVICE"
            gate_pacing_reasons.append("real_device_A1_B_measurement_required")
        elif any(
            v == NOT_EVALUABLE
            for v in (pacing_imp, lat_delta_ms, thr_drop, pwr_inc)
        ):
            gate_pacing_verdict = "PENDING_DEVICE"
            gate_pacing_reasons.append("missing_present_latency_power_or_task_metrics")
        else:
            gate_pacing_verdict = "PASS"

    # --- Gate 3: True-frame fidelity & color ---
    if quality_fidelity_report is None:
        gate_quality_verdict = "PENDING_DEVICE"
        gate_quality_reasons = ["quality_fidelity_report_not_provided"]
    elif quality_fidelity_report.get("passed", False):
        gate_quality_verdict = "PASS"
        gate_quality_reasons = []
    else:
        gate_quality_verdict = "FAIL"
        gate_quality_reasons = list(quality_fidelity_report.get("failures", ["quality_failed"]))

    # --- Gate 4: Data integrity & lifetime ---
    if global_hard_failures:
        gate_integrity_verdict = "FAIL"
        gate_integrity_reasons = list(global_hard_failures)
    else:
        all_real = bool(analyzed) and all(_is_verified_device(r) for r in analyzed.values())
        gate_integrity_verdict = "PASS" if all_real else "PENDING_DEVICE"
        gate_integrity_reasons = (
            [] if all_real else ["offline_integrity_clean_pending_on_device_100_cycle_stress"]
        )

    # Overall release verdict: any FAIL -> FAIL; else any PENDING_DEVICE -> PENDING_DEVICE; else PASS.
    gate_table = [
        {
            "decision": "baseline_passthrough_a0_a1",
            "comparison": "A0 vs A1",
            "verdict": gate_baseline_verdict,
            "fallback_if_failed": "keep_original_passthrough_and_isolate_fix",
            "reasons": gate_baseline_reasons,
        },
        {
            "decision": "real_frame_pacing_b_vs_a1",
            "comparison": "B vs A1",
            "verdict": gate_pacing_verdict,
            "fallback_if_failed": "passthrough_off",
            "reasons": gate_pacing_reasons,
        },
        {
            "decision": "true_frame_fidelity_and_color",
            "comparison": "same_frame_srgb_full_reference",
            "verdict": gate_quality_verdict,
            "fallback_if_failed": "passthrough_off",
            "reasons": gate_quality_reasons,
        },
        {
            "decision": "data_integrity_and_lifetime",
            "comparison": "zero_synthetic_pollution_zero_timeout_monotonic",
            "verdict": gate_integrity_verdict,
            "fallback_if_failed": "disable_experimental_path",
            "reasons": gate_integrity_reasons,
        },
    ]

    verdicts = {row["verdict"] for row in gate_table}
    if "FAIL" in verdicts:
        overall_verdict = "FAIL"
        recommended_mode = "passthrough_off"
    elif "PENDING_DEVICE" in verdicts:
        overall_verdict = "PENDING_DEVICE"
        recommended_mode = "passthrough_off"
    else:
        overall_verdict = "PASS"
        recommended_mode = "real_frame_pacing"

    return {
        "threshold_version": THRESHOLD_VERSION,
        "overall_verdict": overall_verdict,
        "recommended_default_mode": recommended_mode,
        "groups": analyzed,
        "paired_comparisons": {
            "A0_vs_A1": a0_a1_comp,
            "B_vs_A1": b_vs_a1_comp,
        },
        "release_gate_table": gate_table,
    }
