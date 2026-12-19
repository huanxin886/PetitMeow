#!/usr/bin/env python3
"""鱼影检测（fish_det.onnx）3x256 合成 LUT 预处理离线 A/B 评估与参数扫描 CLI。

纯标准库可导入：所有重量级依赖（``numpy`` / ``PIL`` / ``onnxruntime``）均在执行期懒加载，
保证 ``--help`` 与纯算法单元测试在无 ML 依赖的默认 ``python`` 下可直接运行。
前/后处理复用 ``scripts/quantize_fish_det.py``，与 C++ ``FishDetectorOnnx``、
``FishDetLutConfig`` 及 ``ort_session.cpp`` 严格对齐。
"""

from __future__ import annotations

import argparse
from dataclasses import asdict, dataclass
import itertools
import json
from pathlib import Path
import sys
import time
from typing import Any, Callable, Dict, List, Optional, Sequence, Tuple

SCRIPTS_DIR = Path(__file__).resolve().parent
if str(SCRIPTS_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPTS_DIR))

import quantize_fish_det as qfd  # noqa: E402

INPUT_NAME = "images"
OUTPUT_NAME = "output0"
INPUT_W = qfd.INPUT_W
INPUT_H = qfd.INPUT_H
LETTERBOX_PAD_VALUE = qfd.LETTERBOX_PAD_VALUE
PAD_VALUE_F32 = float(LETTERBOX_PAD_VALUE) / 255.0
DEFAULT_CONF_FISH = qfd.DEFAULT_CONF_FISH
DEFAULT_CONF_GOLD = qfd.DEFAULT_CONF_GOLD
DEFAULT_NMS_IOU = qfd.DEFAULT_NMS_IOU
DEFAULT_MODEL_PATH = qfd.DEFAULT_INPUT_MODEL

CANONICAL_GROUPS = ("day", "morning", "dusk", "night")
SUPPORTED_IMAGE_EXTS = frozenset({".png", ".jpg", ".jpeg", ".bmp", ".webp", ".tif", ".tiff"})
POS_DIR_NAMES = frozenset({"positive", "pos", "fish"})
NEG_DIR_NAMES = frozenset({"negative", "neg", "nofish", "no_fish", "empty"})
NEG_FILENAME_TOKENS = ("nofish", "no_fish", "water_only", "empty", "neg")
POS_FILENAME_TOKENS = ("positive", "hasfish", "has_fish")


# ---------------------------------------------------------------------------
# 数据结构
# ---------------------------------------------------------------------------
@dataclass(frozen=True)
class FishDetLutConfig:
    """对齐 C++ ``FishDetLutConfig`` 的 3x256 合成 LUT 参数。"""

    sample_w: int = 64
    sample_h: int = 36
    gain_min: float = 0.75
    gain_max: float = 1.35
    wb_deadzone: float = 0.08
    dark_luma_threshold: float = 0.36
    dark_luma_floor: float = 0.10
    gamma_min: float = 0.72


@dataclass(frozen=True)
class LutResult:
    """单帧计算得到的 3x256 LUT 表与诊断标量。"""

    lut: Tuple[Tuple[float, ...], Tuple[float, ...], Tuple[float, ...]]
    mean_rgb: Tuple[float, float, float]
    luma: float
    max_wb_dev: float
    gains: Tuple[float, float, float]
    gamma: float
    is_identity: bool


@dataclass(frozen=True)
class DatasetSample:
    """数据集发现得到的单张样本记录。"""

    path: Path
    group: str
    is_positive: bool


@dataclass(frozen=True)
class FrameEvalRecord:
    """单帧评测明细（Baseline 或 LUT 组）。"""

    path: str
    group: str
    is_positive: bool
    num_detections: int
    fish_detections: int
    gold_detections: int
    scores: Tuple[float, ...]
    preproc_ms: float
    infer_ms: float
    total_ms: float
    lut_triggered: bool = False
    luma: Optional[float] = None
    gamma: Optional[float] = None
    max_wb_dev: Optional[float] = None


@dataclass(frozen=True)
class ModeMetrics:
    """单个分组在单一模式（Baseline 或 LUT）下的汇总指标。"""

    pos_count: int
    neg_count: int
    pos_det_count: int
    avg_conf: float
    neg_fp_frames: int
    neg_fp_boxes: int
    neg_fp_rate: float
    avg_total_ms: float
    avg_preproc_ms: float
    lut_triggered_frames: int
    lut_trigger_rate: float


@dataclass(frozen=True)
class GroupComparison:
    """单个分组的 Baseline vs. LUT 对比结果。"""

    group: str
    baseline: ModeMetrics
    lut: ModeMetrics
    delta_pos_det: int
    delta_avg_conf: float
    delta_neg_fp_rate: float
    delta_avg_total_ms: float


@dataclass(frozen=True)
class SweepEntry:
    """参数扫描模式下单组超参组合的汇总结果。"""

    params: Dict[str, float]
    config: FishDetLutConfig
    all_comparison: GroupComparison
    group_comparisons: Tuple[GroupComparison, ...]


# ---------------------------------------------------------------------------
# 纯算法函数（仅 stdlib）
# ---------------------------------------------------------------------------
def clamp(value: float, low: float, high: float) -> float:
    if value < low:
        return low
    if value > high:
        return high
    return value


def clamp_int(value: int, low: int, high: int) -> int:
    if value < low:
        return low
    if value > high:
        return high
    return value


def build_lut_from_rgb_means(
    mean_r: float,
    mean_g: float,
    mean_b: float,
    cfg: Optional[FishDetLutConfig] = None,
) -> LutResult:
    """按采样 RGB 均值（[0, 255]）构造 3x256 浮点 LUT，与 C++ 运行期公式完全一致。"""
    c = cfg or FishDetLutConfig()
    luma = (0.299 * mean_r + 0.587 * mean_g + 0.114 * mean_b) / 255.0
    gray = (mean_r + mean_g + mean_b) / 3.0

    raw_r = gray / max(mean_r, 1.0)
    raw_g = gray / max(mean_g, 1.0)
    raw_b = gray / max(mean_b, 1.0)
    max_wb_dev = max(abs(raw_r - 1.0), abs(raw_g - 1.0), abs(raw_b - 1.0))

    if luma >= c.dark_luma_threshold:
        gamma = 1.0
    else:
        denom = max(c.dark_luma_threshold - c.dark_luma_floor, 1e-4)
        t = clamp((c.dark_luma_threshold - luma) / denom, 0.0, 1.0)
        gamma = 1.0 - t * (1.0 - c.gamma_min)

    wb_in_deadzone = max_wb_dev <= c.wb_deadzone
    if wb_in_deadzone:
        gains = (1.0, 1.0, 1.0)
    else:
        gains = (
            clamp(raw_r, c.gain_min, c.gain_max),
            clamp(raw_g, c.gain_min, c.gain_max),
            clamp(raw_b, c.gain_min, c.gain_max),
        )

    is_identity = wb_in_deadzone and (luma >= c.dark_luma_threshold)
    if is_identity:
        ramp = tuple(v / 255.0 for v in range(256))
        lut = (ramp, ramp, ramp)
    else:
        apply_gamma = gamma < 0.9999
        channels: List[Tuple[float, ...]] = []
        for g in gains:
            if apply_gamma:
                table = tuple(
                    clamp((v / 255.0) * g, 0.0, 1.0) ** gamma for v in range(256)
                )
            else:
                table = tuple(clamp((v / 255.0) * g, 0.0, 1.0) for v in range(256))
            channels.append(table)
        lut = (channels[0], channels[1], channels[2])

    return LutResult(
        lut=lut,
        mean_rgb=(mean_r, mean_g, mean_b),
        luma=luma,
        max_wb_dev=max_wb_dev,
        gains=gains,
        gamma=gamma,
        is_identity=is_identity,
    )


def compute_sample_indices(start: int, length: int, count: int) -> List[int]:
    """在 ``[start, start + length)`` 内按均匀步长生成采样索引。"""
    if length <= 0:
        raise ValueError(f"sample span length must be positive, got {length}")
    n = max(1, min(int(count), int(length)))
    return [start + (i * length) // n for i in range(n)]


def parse_roi(roi_str: Optional[str]) -> Optional[Tuple[int, int, int, int]]:
    """解析 ``x,y,w,h`` 格式的可选采样 ROI。"""
    if not roi_str:
        return None
    parts = [p.strip() for p in roi_str.split(",")]
    if len(parts) != 4:
        raise ValueError(f"ROI must be 'x,y,w,h', got {roi_str!r}")
    x, y, w, h = (int(p) for p in parts)
    if w <= 0 or h <= 0:
        raise ValueError(f"ROI width and height must be positive, got {roi_str!r}")
    return (x, y, w, h)


def clamp_roi(
    roi: Optional[Tuple[int, int, int, int]],
    img_w: int,
    img_h: int,
) -> Tuple[int, int, int, int]:
    """将可选 ROI 裁切到图像合法范围；未指定时返回整图。"""
    if roi is None:
        return (0, 0, img_w, img_h)
    rx, ry, rw, rh = roi
    x1 = clamp_int(rx, 0, max(img_w - 1, 0))
    y1 = clamp_int(ry, 0, max(img_h - 1, 0))
    x2 = clamp_int(rx + rw, x1 + 1, img_w)
    y2 = clamp_int(ry + rh, y1 + 1, img_h)
    return (x1, y1, max(1, x2 - x1), max(1, y2 - y1))


# ---------------------------------------------------------------------------
# 数据集发现（仅 stdlib）
# ---------------------------------------------------------------------------
def _is_image_file(path: Path) -> bool:
    return path.is_file() and path.suffix.lower() in SUPPORTED_IMAGE_EXTS


def classify_filename(path: Path, default_label: str = "pos") -> bool:
    """对平铺图片按文件名启发式归类（True=正样本，False=负样本）。"""
    stem_lower = path.stem.lower()
    if any(tok in stem_lower for tok in NEG_FILENAME_TOKENS):
        return False
    if default_label == "neg":
        if any(tok in stem_lower for tok in POS_FILENAME_TOKENS):
            return True
        return False
    return True


def _collect_images_in_group(
    group_dir: Path,
    group_name: str,
    default_label: str,
) -> List[DatasetSample]:
    samples: List[DatasetSample] = []
    for child in sorted(group_dir.iterdir(), key=lambda p: p.name.lower()):
        if child.is_dir():
            lname = child.name.lower()
            if lname in POS_DIR_NAMES:
                for img in sorted(child.rglob("*"), key=lambda p: str(p).lower()):
                    if _is_image_file(img):
                        samples.append(DatasetSample(path=img, group=group_name, is_positive=True))
            elif lname in NEG_DIR_NAMES:
                for img in sorted(child.rglob("*"), key=lambda p: str(p).lower()):
                    if _is_image_file(img):
                        samples.append(DatasetSample(path=img, group=group_name, is_positive=False))
            else:
                for img in sorted(child.rglob("*"), key=lambda p: str(p).lower()):
                    if _is_image_file(img):
                        samples.append(
                            DatasetSample(
                                path=img,
                                group=group_name,
                                is_positive=classify_filename(img, default_label=default_label),
                            )
                        )
        elif _is_image_file(child):
            samples.append(
                DatasetSample(
                    path=child,
                    group=group_name,
                    is_positive=classify_filename(child, default_label=default_label),
                )
            )
    return samples


def discover_dataset(
    dataset_dir: Path,
    *,
    default_label: str = "pos",
    limit_per_group: Optional[int] = None,
) -> Tuple[List[DatasetSample], List[str]]:
    """灵活发现数据集图片与分组顺序。

    支持：
    1. 标准 4 时段目录（``day/``、``morning/``、``dusk/``、``night/``），
       每时段下支持 ``positive/pos/fish`` 与 ``negative/neg/nofish/empty`` 子目录或平铺图片；
    2. 根目录下直接放 ``positive``/``negative`` 子目录；
    3. 无 4 时段子目录时，将一级子目录（或根目录本身）作为自定义分组照常评测。
    """
    if default_label not in ("pos", "neg"):
        raise ValueError(f"default_label must be 'pos' or 'neg', got {default_label!r}")
    root = Path(dataset_dir)
    if not root.exists() or not root.is_dir():
        raise FileNotFoundError(f"dataset directory not found: {root}")

    subdirs = [p for p in sorted(root.iterdir(), key=lambda p: p.name.lower()) if p.is_dir()]
    subdir_map = {p.name.lower(): p for p in subdirs}
    has_canonical = any(g in subdir_map for g in CANONICAL_GROUPS)

    samples: List[DatasetSample] = []
    group_order: List[str] = []

    if has_canonical:
        for g in CANONICAL_GROUPS:
            if g in subdir_map:
                grp_samples = _collect_images_in_group(subdir_map[g], g, default_label)
                if limit_per_group is not None:
                    grp_samples = grp_samples[:limit_per_group]
                if grp_samples:
                    samples.extend(grp_samples)
                    group_order.append(g)
        for sub in subdirs:
            if sub.name.lower() in CANONICAL_GROUPS:
                continue
            grp_samples = _collect_images_in_group(sub, sub.name, default_label)
            if limit_per_group is not None:
                grp_samples = grp_samples[:limit_per_group]
            if grp_samples:
                samples.extend(grp_samples)
                group_order.append(sub.name)
    else:
        has_pos_neg_at_root = any(
            (sub.name.lower() in POS_DIR_NAMES or sub.name.lower() in NEG_DIR_NAMES)
            for sub in subdirs
        )
        if has_pos_neg_at_root or not subdirs:
            root_group = root.name or "default"
            grp_samples = _collect_images_in_group(root, root_group, default_label)
            if limit_per_group is not None:
                grp_samples = grp_samples[:limit_per_group]
            if grp_samples:
                samples.extend(grp_samples)
                group_order.append(root_group)
        else:
            for sub in subdirs:
                grp_samples = _collect_images_in_group(sub, sub.name, default_label)
                if limit_per_group is not None:
                    grp_samples = grp_samples[:limit_per_group]
                if grp_samples:
                    samples.extend(grp_samples)
                    group_order.append(sub.name)
            loose = [
                DatasetSample(
                    path=p,
                    group=root.name or "root",
                    is_positive=classify_filename(p, default_label=default_label),
                )
                for p in sorted(root.iterdir(), key=lambda p: p.name.lower())
                if _is_image_file(p)
            ]
            if limit_per_group is not None:
                loose = loose[:limit_per_group]
            if loose:
                root_group = root.name or "root"
                samples.extend(loose)
                if root_group not in group_order:
                    group_order.append(root_group)

    return samples, group_order


# ---------------------------------------------------------------------------
# 指标聚合与 Markdown 表格格式化（仅 stdlib）
# ---------------------------------------------------------------------------
def aggregate_mode_metrics(records: Sequence[FrameEvalRecord]) -> ModeMetrics:
    pos_records = [r for r in records if r.is_positive]
    neg_records = [r for r in records if not r.is_positive]

    pos_count = len(pos_records)
    neg_count = len(neg_records)
    pos_det_count = sum(r.num_detections for r in pos_records)

    pos_scores = [s for r in pos_records for s in r.scores]
    avg_conf = (sum(pos_scores) / len(pos_scores)) if pos_scores else 0.0

    neg_fp_frames = sum(1 for r in neg_records if r.num_detections > 0)
    neg_fp_boxes = sum(r.num_detections for r in neg_records)
    neg_fp_rate = (neg_fp_frames / neg_count) if neg_count > 0 else 0.0

    total_frames = len(records)
    avg_total_ms = (sum(r.total_ms for r in records) / total_frames) if total_frames > 0 else 0.0
    avg_preproc_ms = (
        (sum(r.preproc_ms for r in records) / total_frames) if total_frames > 0 else 0.0
    )
    lut_triggered_frames = sum(1 for r in records if r.lut_triggered)
    lut_trigger_rate = (lut_triggered_frames / total_frames) if total_frames > 0 else 0.0

    return ModeMetrics(
        pos_count=pos_count,
        neg_count=neg_count,
        pos_det_count=pos_det_count,
        avg_conf=avg_conf,
        neg_fp_frames=neg_fp_frames,
        neg_fp_boxes=neg_fp_boxes,
        neg_fp_rate=neg_fp_rate,
        avg_total_ms=avg_total_ms,
        avg_preproc_ms=avg_preproc_ms,
        lut_triggered_frames=lut_triggered_frames,
        lut_trigger_rate=lut_trigger_rate,
    )


def build_group_comparisons(
    baseline_records: Sequence[FrameEvalRecord],
    lut_records: Sequence[FrameEvalRecord],
    group_order: Sequence[str],
) -> List[GroupComparison]:
    comparisons: List[GroupComparison] = []
    for grp in group_order:
        bm = aggregate_mode_metrics([r for r in baseline_records if r.group == grp])
        lm = aggregate_mode_metrics([r for r in lut_records if r.group == grp])
        comparisons.append(
            GroupComparison(
                group=grp,
                baseline=bm,
                lut=lm,
                delta_pos_det=lm.pos_det_count - bm.pos_det_count,
                delta_avg_conf=lm.avg_conf - bm.avg_conf,
                delta_neg_fp_rate=lm.neg_fp_rate - bm.neg_fp_rate,
                delta_avg_total_ms=lm.avg_total_ms - bm.avg_total_ms,
            )
        )

    b_all = aggregate_mode_metrics(baseline_records)
    l_all = aggregate_mode_metrics(lut_records)
    comparisons.append(
        GroupComparison(
            group="ALL",
            baseline=b_all,
            lut=l_all,
            delta_pos_det=l_all.pos_det_count - b_all.pos_det_count,
            delta_avg_conf=l_all.avg_conf - b_all.avg_conf,
            delta_neg_fp_rate=l_all.neg_fp_rate - b_all.neg_fp_rate,
            delta_avg_total_ms=l_all.avg_total_ms - b_all.avg_total_ms,
        )
    )
    return comparisons


def _fmt_signed_int(val: int) -> str:
    return f"{val:+d}" if val != 0 else "0"


def _fmt_fp(metrics: ModeMetrics) -> str:
    if metrics.neg_count == 0:
        return "N/A"
    return f"{metrics.neg_fp_rate * 100.0:.1f}% ({metrics.neg_fp_boxes})"


def _fmt_delta_fp(comp: GroupComparison) -> str:
    if comp.baseline.neg_count == 0:
        return "N/A"
    return f"{comp.delta_neg_fp_rate * 100.0:+.1f}%"


def format_comparison_markdown(comparisons: Sequence[GroupComparison]) -> str:
    """输出 Baseline (Raw) vs. LUT 分组对比 Markdown 汇总表。"""
    headers = [
        "Group",
        "Pos/Neg",
        "Base Det",
        "LUT Det (Δ)",
        "Base Conf",
        "LUT Conf (Δ)",
        "Base Neg FP%",
        "LUT Neg FP% (Δ)",
        "Base ms (Pre)",
        "LUT ms (Pre, Δ)",
        "LUT Trig%",
    ]
    sep = ["---", "---:", "---:", "---:", "---:", "---:", "---:", "---:", "---:", "---:", "---:"]
    lines = [
        "| " + " | ".join(headers) + " |",
        "| " + " | ".join(sep) + " |",
    ]
    for c in comparisons:
        b = c.baseline
        l = c.lut
        row = [
            f"**{c.group}**" if c.group == "ALL" else c.group,
            f"{b.pos_count}/{b.neg_count}",
            str(b.pos_det_count),
            f"{l.pos_det_count} ({_fmt_signed_int(c.delta_pos_det)})",
            f"{b.avg_conf:.4f}",
            f"{l.avg_conf:.4f} ({c.delta_avg_conf:+.4f})",
            _fmt_fp(b),
            f"{_fmt_fp(l)} ({_fmt_delta_fp(c)})",
            f"{b.avg_total_ms:.2f} ({b.avg_preproc_ms:.2f})",
            f"{l.avg_total_ms:.2f} ({l.avg_preproc_ms:.2f}, {c.delta_avg_total_ms:+.2f})",
            f"{l.lut_trigger_rate * 100.0:.1f}%",
        ]
        lines.append("| " + " | ".join(row) + " |")
    return "\n".join(lines)


def format_sweep_markdown(entries: Sequence[SweepEntry]) -> str:
    """输出参数扫描模式 Markdown 对比汇总表。"""
    if not entries:
        return ""
    param_keys = list(entries[0].params.keys())
    headers = [
        *param_keys,
        "Base Det",
        "LUT Det (Δ)",
        "LUT Conf (Δ)",
        "LUT Neg FP% (Δ)",
        "LUT ms (Pre, Δ)",
        "LUT Trig%",
    ]
    sep = ["---:" for _ in param_keys] + ["---:", "---:", "---:", "---:", "---:", "---:"]
    lines = [
        "| " + " | ".join(headers) + " |",
        "| " + " | ".join(sep) + " |",
    ]
    for entry in entries:
        c = entry.all_comparison
        b = c.baseline
        l = c.lut
        row = [
            *[f"{entry.params[k]:.3f}" for k in param_keys],
            str(b.pos_det_count),
            f"{l.pos_det_count} ({_fmt_signed_int(c.delta_pos_det)})",
            f"{l.avg_conf:.4f} ({c.delta_avg_conf:+.4f})",
            f"{_fmt_fp(l)} ({_fmt_delta_fp(c)})",
            f"{l.avg_total_ms:.2f} ({l.avg_preproc_ms:.2f}, {c.delta_avg_total_ms:+.2f})",
            f"{l.lut_trigger_rate * 100.0:.1f}%",
        ]
        lines.append("| " + " | ".join(row) + " |")
    return "\n".join(lines)


# ---------------------------------------------------------------------------
# 运行时图像与 ONNX 推理函数（懒加载 numpy / PIL / onnxruntime）
# ---------------------------------------------------------------------------
def sample_rgb_means_from_array(
    rgb_u8: Any,
    cfg: FishDetLutConfig,
    roi: Optional[Tuple[int, int, int, int]] = None,
) -> Tuple[float, float, float]:
    """按 ``sample_w x sample_h`` 均匀步长采样 RGB 像素并计算各通道均值（[0, 255]）。"""
    img_h, img_w = int(rgb_u8.shape[0]), int(rgb_u8.shape[1])
    rx, ry, rw, rh = clamp_roi(roi, img_w, img_h)
    xs = compute_sample_indices(rx, rw, cfg.sample_w)
    ys = compute_sample_indices(ry, rh, cfg.sample_h)
    sampled = rgb_u8[ys][:, xs]
    means = sampled.mean(axis=(0, 1))
    return (float(means[0]), float(means[1]), float(means[2]))


def preprocess_letterbox_lut_image(
    rgb_u8: Any,
    cfg: FishDetLutConfig,
    *,
    roi: Optional[Tuple[int, int, int, int]] = None,
    input_w: int = INPUT_W,
    input_h: int = INPUT_H,
) -> Tuple[Any, qfd.FishLetterboxMeta, LutResult]:
    """融合 3x256 查表 + 精确双线性 letterbox，直接输出 ``[1, 3, 384, 640]`` FP32 NCHW。"""
    import numpy as np  # type: ignore[import-not-found]

    arr = np.asarray(rgb_u8, dtype=np.uint8)
    if arr.ndim != 3 or arr.shape[2] < 3:
        raise ValueError(f"expected HWC RGB image, got shape {arr.shape}")
    rgb = arr[:, :, :3]
    sh, sw = int(rgb.shape[0]), int(rgb.shape[1])

    mean_r, mean_g, mean_b = sample_rgb_means_from_array(rgb, cfg, roi=roi)
    lut_res = build_lut_from_rgb_means(mean_r, mean_g, mean_b, cfg)
    lut_arr = np.asarray(lut_res.lut, dtype=np.float32)

    meta = qfd.compute_letterbox_meta(sw, sh, input_w=input_w, input_h=input_h)
    resized = qfd.resize_bilinear_exact_numpy(rgb, meta.resized_w, meta.resized_h)

    pad_val = np.float32(float(LETTERBOX_PAD_VALUE)) / np.float32(255.0)
    tensor = np.full((1, 3, input_h, input_w), pad_val, dtype=np.float32)
    y0, y1 = meta.pad_y, meta.pad_y + meta.resized_h
    x0, x1 = meta.pad_x, meta.pad_x + meta.resized_w
    tensor[0, 0, y0:y1, x0:x1] = lut_arr[0][resized[:, :, 0]]
    tensor[0, 1, y0:y1, x0:x1] = lut_arr[1][resized[:, :, 1]]
    tensor[0, 2, y0:y1, x0:x1] = lut_arr[2][resized[:, :, 2]]
    return tensor, meta, lut_res


def load_rgb_u8(path: Path) -> Any:
    import numpy as np  # type: ignore[import-not-found]
    from PIL import Image  # type: ignore[import-not-found]

    with Image.open(path) as im:
        return np.asarray(im.convert("RGB"), dtype=np.uint8)


class OnnxFishRunner:
    """复用 ``quantize_fish_det.create_ort_session`` 的薄推理封装。"""

    def __init__(
        self,
        model_path: Path,
        *,
        threads: int = 2,
        ep_mode: str = "cpu",
    ) -> None:
        self.model_path = Path(model_path)
        if not self.model_path.is_file():
            raise FileNotFoundError(f"ONNX model not found: {self.model_path}")
        self.session, self.active_providers, self.xnnpack_enabled = qfd.create_ort_session(
            self.model_path,
            threads=threads,
            ep_mode=ep_mode,
        )
        in_names = [i.name for i in self.session.get_inputs()]
        out_names = [o.name for o in self.session.get_outputs()]
        self.input_name = INPUT_NAME if INPUT_NAME in in_names else in_names[0]
        self.output_name = OUTPUT_NAME if OUTPUT_NAME in out_names else out_names[0]

    def warmup(self, rounds: int = 1) -> None:
        if rounds <= 0:
            return
        import numpy as np  # type: ignore[import-not-found]

        dummy = np.full((1, 3, INPUT_H, INPUT_W), PAD_VALUE_F32, dtype=np.float32)
        for _ in range(rounds):
            self.session.run([self.output_name], {self.input_name: dummy})

    def infer(self, tensor: Any) -> Any:
        return self.session.run([self.output_name], {self.input_name: tensor})[0]


def evaluate_dataset_mode(
    samples: Sequence[DatasetSample],
    infer_fn: Callable[[Any], Any],
    *,
    mode: str,
    cfg: Optional[FishDetLutConfig] = None,
    roi: Optional[Tuple[int, int, int, int]] = None,
    conf_fish: float = DEFAULT_CONF_FISH,
    conf_gold: float = DEFAULT_CONF_GOLD,
    nms_iou: float = DEFAULT_NMS_IOU,
    preloaded_images: Optional[Sequence[Any]] = None,
) -> List[FrameEvalRecord]:
    """按指定模式（``'raw'`` 或 ``'lut'``）评测整个样本集，分别记录前处理与总耗时。"""
    lut_cfg = cfg or FishDetLutConfig()
    records: List[FrameEvalRecord] = []

    for idx, sample in enumerate(samples):
        rgb_u8 = preloaded_images[idx] if preloaded_images is not None else load_rgb_u8(sample.path)

        t0 = time.perf_counter()
        lut_res: Optional[LutResult] = None
        if mode == "raw":
            tensor, meta = qfd.preprocess_letterbox_image(rgb_u8, input_w=INPUT_W, input_h=INPUT_H, is_bgr=False)
        elif mode == "lut":
            tensor, meta, lut_res = preprocess_letterbox_lut_image(
                rgb_u8,
                lut_cfg,
                roi=roi,
                input_w=INPUT_W,
                input_h=INPUT_H,
            )
        else:
            raise ValueError(f"unsupported mode: {mode!r}")
        t1 = time.perf_counter()

        raw_out = infer_fn(tensor)
        boxes = qfd.decode_fish_output(
            raw_out,
            meta,
            conf_fish=conf_fish,
            conf_gold=conf_gold,
            nms_iou=nms_iou,
        )
        t2 = time.perf_counter()

        preproc_ms = (t1 - t0) * 1000.0
        infer_ms = (t2 - t1) * 1000.0
        total_ms = (t2 - t0) * 1000.0
        gold_cnt = sum(1 for b in boxes if b.is_gold)
        fish_cnt = len(boxes) - gold_cnt

        records.append(
            FrameEvalRecord(
                path=str(sample.path),
                group=sample.group,
                is_positive=sample.is_positive,
                num_detections=len(boxes),
                fish_detections=fish_cnt,
                gold_detections=gold_cnt,
                scores=tuple(float(b.score) for b in boxes),
                preproc_ms=preproc_ms,
                infer_ms=infer_ms,
                total_ms=total_ms,
                lut_triggered=(not lut_res.is_identity) if lut_res is not None else False,
                luma=lut_res.luma if lut_res is not None else None,
                gamma=lut_res.gamma if lut_res is not None else None,
                max_wb_dev=lut_res.max_wb_dev if lut_res is not None else None,
            )
        )
    return records


# ---------------------------------------------------------------------------
# 参数扫描与 CLI
# ---------------------------------------------------------------------------
def parse_float_list(raw: Optional[str]) -> Optional[List[float]]:
    if not raw:
        return None
    vals = [float(p.strip()) for p in raw.split(",") if p.strip()]
    if not vals:
        raise ValueError(f"expected non-empty comma-separated float list, got {raw!r}")
    return vals


def build_sweep_configs(
    base_cfg: FishDetLutConfig,
    *,
    sweep_gain_max: Optional[Sequence[float]] = None,
    sweep_dark_threshold: Optional[Sequence[float]] = None,
    sweep_gamma_min: Optional[Sequence[float]] = None,
    sweep_wb_deadzone: Optional[Sequence[float]] = None,
) -> List[Tuple[Dict[str, float], FishDetLutConfig]]:
    """构造参数扫描的笛卡尔积配置列表。"""
    axes: List[Tuple[str, List[float]]] = []
    if sweep_gain_max:
        axes.append(("gain_max", list(sweep_gain_max)))
    if sweep_dark_threshold:
        axes.append(("dark_luma_threshold", list(sweep_dark_threshold)))
    if sweep_gamma_min:
        axes.append(("gamma_min", list(sweep_gamma_min)))
    if sweep_wb_deadzone:
        axes.append(("wb_deadzone", list(sweep_wb_deadzone)))
    if not axes:
        return []

    keys = [k for k, _ in axes]
    val_lists = [vs for _, vs in axes]
    base_dict = asdict(base_cfg)
    out: List[Tuple[Dict[str, float], FishDetLutConfig]] = []
    for combo in itertools.product(*val_lists):
        params = dict(zip(keys, combo))
        out.append((params, FishDetLutConfig(**{**base_dict, **params})))
    return out


def build_arg_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description=(
            "鱼影检测（fish_det.onnx）离线 A/B 评估脚本：对比 Baseline (Raw) 与 3x256 合成 LUT 预处理，"
            "支持 4 时段/自定义分组汇总与超参网格扫描。"
        ),
        formatter_class=argparse.ArgumentDefaultsHelpFormatter,
    )
    parser.add_argument(
        "--dataset-dir",
        type=Path,
        required=True,
        help="评测数据集根目录（支持 day/morning/dusk/night 四时段或自定义分组）。",
    )
    parser.add_argument(
        "--model",
        type=Path,
        default=DEFAULT_MODEL_PATH,
        help="ONNX 鱼影检测模型路径。",
    )
    parser.add_argument(
        "--default-label",
        choices=("pos", "neg"),
        default="pos",
        help="平铺图片在无明确正负子目录/文件名标记时的默认标签。",
    )
    parser.add_argument(
        "--roi",
        type=str,
        default=None,
        help="可选 LUT 采样 ROI（原图像素坐标）：x,y,w,h。",
    )
    parser.add_argument(
        "--limit",
        type=int,
        default=None,
        help="可选每个分组最多评测的图片数（便于快速冒烟）。",
    )
    parser.add_argument(
        "--threads",
        type=int,
        default=2,
        help="ORT 推理线程数。",
    )
    parser.add_argument(
        "--ep",
        choices=("cpu", "auto", "xnnpack"),
        default="cpu",
        help="ORT ExecutionProvider 模式。",
    )
    parser.add_argument(
        "--warmup",
        type=int,
        default=1,
        help="计时前的模型预热次数。",
    )
    parser.add_argument(
        "--json-out",
        type=Path,
        default=None,
        help="可选 JSON 详细结果输出路径。",
    )
    parser.add_argument(
        "--include-per-frame",
        action="store_true",
        help="在 --json-out 中附带每帧详细记录。",
    )

    post_grp = parser.add_argument_group("Model post-processing")
    post_grp.add_argument("--conf-fish", type=float, default=DEFAULT_CONF_FISH)
    post_grp.add_argument("--conf-gold", type=float, default=DEFAULT_CONF_GOLD)
    post_grp.add_argument("--nms-iou", type=float, default=DEFAULT_NMS_IOU)

    lut_grp = parser.add_argument_group("LUT parameters (FishDetLutConfig)")
    lut_grp.add_argument("--sample-w", type=int, default=FishDetLutConfig.sample_w)
    lut_grp.add_argument("--sample-h", type=int, default=FishDetLutConfig.sample_h)
    lut_grp.add_argument("--gain-min", type=float, default=FishDetLutConfig.gain_min)
    lut_grp.add_argument("--gain-max", type=float, default=FishDetLutConfig.gain_max)
    lut_grp.add_argument("--wb-deadzone", type=float, default=FishDetLutConfig.wb_deadzone)
    lut_grp.add_argument(
        "--dark-luma-threshold", type=float, default=FishDetLutConfig.dark_luma_threshold
    )
    lut_grp.add_argument(
        "--dark-luma-floor", type=float, default=FishDetLutConfig.dark_luma_floor
    )
    lut_grp.add_argument("--gamma-min", type=float, default=FishDetLutConfig.gamma_min)

    sweep_grp = parser.add_argument_group("Parameter sweep mode")
    sweep_grp.add_argument(
        "--sweep-gain-max",
        type=str,
        default=None,
        help="逗号分隔的 gain_max 扫描列表，例如 1.25,1.35,1.45。",
    )
    sweep_grp.add_argument(
        "--sweep-dark-threshold",
        type=str,
        default=None,
        help="逗号分隔的 dark_luma_threshold 扫描列表，例如 0.30,0.36,0.42。",
    )
    sweep_grp.add_argument(
        "--sweep-gamma-min",
        type=str,
        default=None,
        help="逗号分隔的 gamma_min 扫描列表，例如 0.68,0.72,0.78。",
    )
    sweep_grp.add_argument(
        "--sweep-wb-deadzone",
        type=str,
        default=None,
        help="逗号分隔的 wb_deadzone 扫描列表，例如 0.05,0.08,0.12。",
    )
    return parser


def _serialize_comparison(comp: GroupComparison) -> Dict[str, Any]:
    return {
        "group": comp.group,
        "baseline": asdict(comp.baseline),
        "lut": asdict(comp.lut),
        "delta": {
            "pos_det_count": comp.delta_pos_det,
            "avg_conf": comp.delta_avg_conf,
            "neg_fp_rate": comp.delta_neg_fp_rate,
            "avg_total_ms": comp.delta_avg_total_ms,
        },
    }


def main(argv: Optional[Sequence[str]] = None) -> int:
    parser = build_arg_parser()
    args = parser.parse_args(argv)

    roi = parse_roi(args.roi)
    base_cfg = FishDetLutConfig(
        sample_w=args.sample_w,
        sample_h=args.sample_h,
        gain_min=args.gain_min,
        gain_max=args.gain_max,
        wb_deadzone=args.wb_deadzone,
        dark_luma_threshold=args.dark_luma_threshold,
        dark_luma_floor=args.dark_luma_floor,
        gamma_min=args.gamma_min,
    )

    samples, group_order = discover_dataset(
        args.dataset_dir,
        default_label=args.default_label,
        limit_per_group=args.limit,
    )
    if not samples:
        print(f"No supported images found under: {args.dataset_dir}", file=sys.stderr)
        return 2

    runner = OnnxFishRunner(args.model, threads=args.threads, ep_mode=args.ep)
    runner.warmup(args.warmup)

    sweep_configs = build_sweep_configs(
        base_cfg,
        sweep_gain_max=parse_float_list(args.sweep_gain_max),
        sweep_dark_threshold=parse_float_list(args.sweep_dark_threshold),
        sweep_gamma_min=parse_float_list(args.sweep_gamma_min),
        sweep_wb_deadzone=parse_float_list(args.sweep_wb_deadzone),
    )

    # 扫参模式下预加载图像，避免多组参数重复磁盘 I/O 干扰耗时对比。
    preloaded = [load_rgb_u8(s.path) for s in samples] if sweep_configs else None

    baseline_records = evaluate_dataset_mode(
        samples,
        runner.infer,
        mode="raw",
        roi=roi,
        conf_fish=args.conf_fish,
        conf_gold=args.conf_gold,
        nms_iou=args.nms_iou,
        preloaded_images=preloaded,
    )

    report: Dict[str, Any] = {
        "model": str(args.model),
        "dataset_dir": str(args.dataset_dir),
        "active_providers": runner.active_providers,
        "groups": group_order,
        "total_images": len(samples),
        "roi": list(roi) if roi is not None else None,
        "thresholds": {
            "conf_fish": args.conf_fish,
            "conf_gold": args.conf_gold,
            "nms_iou": args.nms_iou,
        },
        "base_lut_config": asdict(base_cfg),
    }

    if sweep_configs:
        sweep_entries: List[SweepEntry] = []
        for params, cfg in sweep_configs:
            lut_records = evaluate_dataset_mode(
                samples,
                runner.infer,
                mode="lut",
                cfg=cfg,
                roi=roi,
                conf_fish=args.conf_fish,
                conf_gold=args.conf_gold,
                nms_iou=args.nms_iou,
                preloaded_images=preloaded,
            )
            comps = build_group_comparisons(baseline_records, lut_records, group_order)
            sweep_entries.append(
                SweepEntry(
                    params=params,
                    config=cfg,
                    all_comparison=comps[-1],
                    group_comparisons=tuple(comps),
                )
            )
        print(f"### Fish Detection LUT Parameter Sweep ({len(samples)} images)\n")
        print(format_sweep_markdown(sweep_entries))
        report["mode"] = "sweep"
        report["sweep"] = [
            {
                "params": e.params,
                "lut_config": asdict(e.config),
                "all": _serialize_comparison(e.all_comparison),
                "groups": [_serialize_comparison(c) for c in e.group_comparisons],
            }
            for e in sweep_entries
        ]
    else:
        lut_records = evaluate_dataset_mode(
            samples,
            runner.infer,
            mode="lut",
            cfg=base_cfg,
            roi=roi,
            conf_fish=args.conf_fish,
            conf_gold=args.conf_gold,
            nms_iou=args.nms_iou,
            preloaded_images=preloaded,
        )
        comparisons = build_group_comparisons(baseline_records, lut_records, group_order)
        print(f"### Fish Detection Offline A/B Evaluation ({len(samples)} images)\n")
        print(format_comparison_markdown(comparisons))
        report["mode"] = "single"
        report["comparisons"] = [_serialize_comparison(c) for c in comparisons]
        if args.include_per_frame:
            report["baseline_frames"] = [asdict(r) for r in baseline_records]
            report["lut_frames"] = [asdict(r) for r in lut_records]

    if args.json_out is not None:
        qfd._atomic_write_text_lf(
            args.json_out,
            json.dumps(report, indent=2, ensure_ascii=False) + "\n",
        )
        print(f"\nSaved JSON report to: {args.json_out}")

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
