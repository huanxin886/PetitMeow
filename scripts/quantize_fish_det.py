#!/usr/bin/env python3
"""鱼影检测模型（fish_det.onnx, YOLOv8n 384x640）离线静态 INT8 QDQ 量化与基准 CLI。

纯标准库可导入：所有重量级依赖（``numpy`` / ``PIL`` / ``onnx`` / ``onnxruntime``）
均在执行期按需懒加载，保证 ``--help``、``--dry-run`` 与离线单元测在零 ML 依赖环境中直接运行。
预处理、解码与 ORT Session 配置严格对齐 ``agent/src/coastal_ai.cpp`` 与 ``agent/src/ort_session.cpp``。
"""

from __future__ import annotations

import argparse
from dataclasses import dataclass
import hashlib
import importlib.util
import io
import json
import math
import os
from pathlib import Path
import random
import statistics
import sys
import tempfile
import time
from typing import Any, Dict, Iterable, List, Optional, Sequence, Tuple
import zipfile

SCRIPTS_DIR = Path(__file__).resolve().parent
REPO_ROOT = SCRIPTS_DIR.parent
DEFAULT_INPUT_MODEL = REPO_ROOT / "resource" / "resource" / "model" / "detect" / "fishing" / "fish_det.onnx"

# 与 agent/include/petit/coastal_ai.hpp (FishDetectorOnnx) 及 water_fish_vision.cpp:108 对齐。
INPUT_W = 640
INPUT_H = 384
LETTERBOX_PAD_VALUE = 114
DEFAULT_CONF_FISH = 0.18
DEFAULT_CONF_GOLD = 0.24
DEFAULT_NMS_IOU = 0.45
DEFAULT_ZIP_COMPRESS_LEVEL = 6
DEFAULT_TARGET_OPSET = 13

SUPPORTED_IMAGE_EXTS = (".png", ".jpg", ".jpeg", ".bmp", ".webp")
TAIL_DECODE_OPS = frozenset(
    {
        "Add",
        "Cast",
        "Concat",
        "Constant",
        "ConstantOfShape",
        "Div",
        "Gather",
        "Mul",
        "Range",
        "Reshape",
        "Shape",
        "Sigmoid",
        "Slice",
        "Softmax",
        "Split",
        "Squeeze",
        "Sub",
        "Transpose",
        "Unsqueeze",
    }
)
OP_TYPE_PRESETS: Dict[str, Optional[List[str]]] = {
    # YOLOv8n 中 SiLU = x * Sigmoid(x) 的微负区间对激活量化敏感；仅量化 Conv/池化/拼接可保留 SiLU FP32 精度。
    "conv": ["Conv"],
    "conv-pool": ["Conv", "Add", "Concat", "MaxPool", "Resize"],
    "all": None,
}


@dataclass(frozen=True)
class FishLetterboxMeta:
    """对齐 ``petit::FishLetterboxMeta`` 的 letterbox 几何元数据。"""

    src_w: int
    src_h: int
    input_w: int = INPUT_W
    input_h: int = INPUT_H
    resized_w: int = 0
    resized_h: int = 0
    pad_x: int = 0
    pad_y: int = 0
    scale: float = 1.0


@dataclass(frozen=True)
class FishDetBox:
    """对齐 ``petit::FishDetBox`` 的单条检测框（原图坐标空间）。"""

    x1: float
    y1: float
    x2: float
    y2: float
    score: float
    class_id: int
    is_gold: bool


@dataclass(frozen=True)
class NodeSpec:
    """无 onnx 依赖的轻量图节点视图，供尾层敏感节点识别与纯 stdlib 单测复用。"""

    name: str
    op_type: str
    inputs: Tuple[str, ...]
    outputs: Tuple[str, ...]
    weight_shape: Optional[Tuple[int, ...]] = None


def _lround_nonneg(value: float) -> int:
    # 对齐 C++ std::lround（正数半入，避免 Python 内置 round 的银行家舍入差异）。
    return int(math.floor(value + 0.5))


def compute_letterbox_meta(
    src_w: int,
    src_h: int,
    input_w: int = INPUT_W,
    input_h: int = INPUT_H,
) -> FishLetterboxMeta:
    """计算与 ``FishDetectorOnnx::preprocess_letterbox`` 完全一致的缩放与留边参数。"""
    if src_w <= 0 or src_h <= 0 or input_w <= 0 or input_h <= 0:
        raise ValueError(f"invalid image/input geometry: src=({src_w},{src_h}) input=({input_w},{input_h})")
    scale = min(float(input_w) / float(src_w), float(input_h) / float(src_h))
    nw = max(1, min(input_w, _lround_nonneg(float(src_w) * scale)))
    nh = max(1, min(input_h, _lround_nonneg(float(src_h) * scale)))
    pad_x = (input_w - nw) // 2
    pad_y = (input_h - nh) // 2
    return FishLetterboxMeta(
        src_w=src_w,
        src_h=src_h,
        input_w=input_w,
        input_h=input_h,
        resized_w=nw,
        resized_h=nh,
        pad_x=pad_x,
        pad_y=pad_y,
        scale=scale,
    )


def compute_box_iou(a: FishDetBox, b: FishDetBox) -> float:
    ix0 = max(a.x1, b.x1)
    iy0 = max(a.y1, b.y1)
    ix1 = min(a.x2, b.x2)
    iy1 = min(a.y2, b.y2)
    iw = max(0.0, ix1 - ix0)
    ih = max(0.0, iy1 - iy0)
    inter = iw * ih
    area_a = max(0.0, a.x2 - a.x1) * max(0.0, a.y2 - a.y1)
    area_b = max(0.0, b.x2 - b.x1) * max(0.0, b.y2 - b.y1)
    denom = area_a + area_b - inter
    return (inter / denom) if denom > 1e-12 else 0.0


def nms_per_class(candidates: Sequence[FishDetBox], nms_iou: float = DEFAULT_NMS_IOU) -> List[FishDetBox]:
    """按类贪心 NMS，排序键与抑制边界（严格 ``>``）对齐 ``coastal_ai.cpp:478-510``。"""
    if not candidates:
        return []
    ordered = sorted(candidates, key=lambda b: (-b.score, b.class_id, b.x1, b.y1))
    kept: List[FishDetBox] = []
    suppressed = [False] * len(ordered)
    for i, bi in enumerate(ordered):
        if suppressed[i]:
            continue
        kept.append(bi)
        for j in range(i + 1, len(ordered)):
            if suppressed[j] or ordered[j].class_id != bi.class_id:
                continue
            if compute_box_iou(bi, ordered[j]) > nms_iou:
                suppressed[j] = True
    return kept


def decode_fish_output(
    raw_output: Any,
    meta: FishLetterboxMeta,
    *,
    conf_fish: float = DEFAULT_CONF_FISH,
    conf_gold: float = DEFAULT_CONF_GOLD,
    nms_iou: float = DEFAULT_NMS_IOU,
) -> List[FishDetBox]:
    """解码 YOLOv8n ``[1,6,5040]``（及转置/2D 变体）输出，语义对齐 ``coastal_ai.cpp:512-616``。"""
    if meta.scale <= 0.0 or meta.src_w <= 0 or meta.src_h <= 0:
        return []

    # 兼容 NumPy ndarray（走向量化阈值过滤避免 Python 层 5040 次循环）与纯 Python 嵌套列表。
    if hasattr(raw_output, "shape") and hasattr(raw_output, "ndim"):
        return _decode_fish_output_numpy(raw_output, meta, conf_fish=conf_fish, conf_gold=conf_gold, nms_iou=nms_iou)

    if not raw_output:
        return []
    matrix = raw_output[0] if (isinstance(raw_output[0], (list, tuple)) and raw_output[0] and isinstance(raw_output[0][0], (list, tuple))) else raw_output
    if not matrix or not matrix[0]:
        return []
    d0 = len(matrix)
    d1 = len(matrix[0])
    channels_first = _infer_channels_first(d0, d1)
    num_attrs = d0 if channels_first else d1
    num_anchors = d1 if channels_first else d0
    if num_attrs < 5 or num_anchors == 0:
        return []
    num_classes = num_attrs - 4
    inv_scale = 1.0 / meta.scale
    max_x = float(meta.src_w)
    max_y = float(meta.src_h)

    candidates: List[FishDetBox] = []
    for idx in range(num_anchors):
        best_cls = -1
        best_score = -1.0
        for c in range(num_classes):
            val = float(matrix[4 + c][idx] if channels_first else matrix[idx][4 + c])
            if math.isfinite(val) and val > best_score:
                best_score = val
                best_cls = c
        if best_cls < 0:
            continue
        is_gold = best_cls == 1
        if best_score < (conf_gold if is_gold else conf_fish):
            continue
        cx = float(matrix[0][idx] if channels_first else matrix[idx][0])
        cy = float(matrix[1][idx] if channels_first else matrix[idx][1])
        bw = float(matrix[2][idx] if channels_first else matrix[idx][2])
        bh = float(matrix[3][idx] if channels_first else matrix[idx][3])
        box = _anchor_to_box(cx, cy, bw, bh, best_score, best_cls, is_gold, meta, inv_scale, max_x, max_y)
        if box is not None:
            candidates.append(box)
    return nms_per_class(candidates, nms_iou)


def _infer_channels_first(d0: int, d1: int) -> bool:
    if d0 == 6 and d1 != 6:
        return True
    if d1 == 6 and d0 != 6:
        return False
    return d0 <= d1


def _anchor_to_box(
    cx: float,
    cy: float,
    bw: float,
    bh: float,
    score: float,
    class_id: int,
    is_gold: bool,
    meta: FishLetterboxMeta,
    inv_scale: float,
    max_x: float,
    max_y: float,
) -> Optional[FishDetBox]:
    if not (math.isfinite(cx) and math.isfinite(cy) and math.isfinite(bw) and math.isfinite(bh)):
        return None
    if bw <= 0.0 or bh <= 0.0:
        return None
    ox = (cx - float(meta.pad_x)) * inv_scale
    oy = (cy - float(meta.pad_y)) * inv_scale
    ow = bw * inv_scale
    oh = bh * inv_scale
    x1 = max(0.0, min(max_x, ox - ow * 0.5))
    y1 = max(0.0, min(max_y, oy - oh * 0.5))
    x2 = max(0.0, min(max_x, ox + ow * 0.5))
    y2 = max(0.0, min(max_y, oy + oh * 0.5))
    if x2 <= x1 or y2 <= y1:
        return None
    return FishDetBox(x1=x1, y1=y1, x2=x2, y2=y2, score=score, class_id=class_id, is_gold=is_gold)


def _decode_fish_output_numpy(
    arr: Any,
    meta: FishLetterboxMeta,
    *,
    conf_fish: float,
    conf_gold: float,
    nms_iou: float,
) -> List[FishDetBox]:
    import numpy as np  # type: ignore[import-not-found]

    a = np.asarray(arr, dtype=np.float64)
    if a.ndim == 3 and a.shape[0] == 1:
        a = a[0]
    elif a.ndim != 2:
        return []
    d0, d1 = a.shape
    if d0 <= 0 or d1 <= 0:
        return []
    channels_first = _infer_channels_first(d0, d1)
    mat = a if channels_first else a.T
    if mat.shape[0] < 5:
        return []

    scores = mat[4:, :]
    # 将非有限值压至 -inf，保证 argmax 与阈值比较行为与 C++ isfinite 过滤一致。
    safe_scores = np.where(np.isfinite(scores), scores, -np.inf)
    best_cls = np.argmax(safe_scores, axis=0)
    best_score = safe_scores[best_cls, np.arange(mat.shape[1])]
    thresholds = np.where(best_cls == 1, conf_gold, conf_fish)
    keep_idx = np.flatnonzero(best_score >= thresholds)
    if keep_idx.size == 0:
        return []

    inv_scale = 1.0 / meta.scale
    max_x = float(meta.src_w)
    max_y = float(meta.src_h)
    candidates: List[FishDetBox] = []
    for i in keep_idx.tolist():
        cls_id = int(best_cls[i])
        box = _anchor_to_box(
            float(mat[0, i]),
            float(mat[1, i]),
            float(mat[2, i]),
            float(mat[3, i]),
            float(best_score[i]),
            cls_id,
            cls_id == 1,
            meta,
            inv_scale,
            max_x,
            max_y,
        )
        if box is not None:
            candidates.append(box)
    return nms_per_class(candidates, nms_iou)


def resize_bilinear_exact_numpy(img_u8: Any, dst_w: int, dst_h: int) -> Any:
    """像素级对齐 ``agent/src/image.cpp:51-87`` 的双线性插值。

    不用 ``PIL.Image.BILINEAR`` 的原因：Pillow 在缩小时会自动加宽三角抗锯齿核，
    而移动端 C++ 运行时使用固定 2x2 双线性采样与 ``std::lround``；用 NumPy 精确复现可消除校准域漂移。
    """
    import numpy as np  # type: ignore[import-not-found]

    src = np.asarray(img_u8, dtype=np.uint8)
    sh, sw = src.shape[:2]
    if sw == dst_w and sh == dst_h:
        return src.copy()

    sx = float(sw) / float(dst_w)
    sy = float(sh) / float(dst_h)
    fx = (np.arange(dst_w, dtype=np.float64) + 0.5) * sx - 0.5
    fy = (np.arange(dst_h, dtype=np.float64) + 0.5) * sy - 0.5
    x0 = np.floor(fx).astype(np.int64)
    y0 = np.floor(fy).astype(np.int64)
    wx = (fx - x0)[None, :, None]
    wy = (fy - y0)[:, None, None]
    cx0 = np.clip(x0, 0, sw - 1)
    cx1 = np.clip(x0 + 1, 0, sw - 1)
    cy0 = np.clip(y0, 0, sh - 1)
    cy1 = np.clip(y0 + 1, 0, sh - 1)

    r0 = src[cy0].astype(np.float64)
    r1 = src[cy1].astype(np.float64)
    top = r0[:, cx0, :] * (1.0 - wx) + r0[:, cx1, :] * wx
    bot = r1[:, cx0, :] * (1.0 - wx) + r1[:, cx1, :] * wx
    val = top * (1.0 - wy) + bot * wy
    return np.clip(np.floor(val + 0.5), 0.0, 255.0).astype(np.uint8)


def preprocess_letterbox_image(
    img_u8: Any,
    *,
    input_w: int = INPUT_W,
    input_h: int = INPUT_H,
    is_bgr: bool = False,
) -> Tuple[Any, FishLetterboxMeta]:
    """将 HWC uint8 图像（默认 RGB；``is_bgr=True`` 时按 BGR->RGB 翻转）转为 ``[1,3,384,640]`` FP32。"""
    import numpy as np  # type: ignore[import-not-found]

    arr = np.asarray(img_u8, dtype=np.uint8)
    if arr.ndim != 3 or arr.shape[2] < 3:
        raise ValueError(f"expected HWC image with >=3 channels, got shape {arr.shape}")
    sh, sw = int(arr.shape[0]), int(arr.shape[1])
    meta = compute_letterbox_meta(sw, sh, input_w=input_w, input_h=input_h)
    rgb = arr[:, :, [2, 1, 0]] if is_bgr else arr[:, :, :3]
    resized = resize_bilinear_exact_numpy(rgb, meta.resized_w, meta.resized_h)

    inv255 = np.float32(1.0) / np.float32(255.0)
    pad_val = np.float32(float(LETTERBOX_PAD_VALUE)) * inv255
    tensor = np.full((1, 3, input_h, input_w), pad_val, dtype=np.float32)
    patch = resized.transpose(2, 0, 1).astype(np.float32) * inv255
    tensor[0, :, meta.pad_y : meta.pad_y + meta.resized_h, meta.pad_x : meta.pad_x + meta.resized_w] = patch
    return tensor, meta


def load_image_letterbox(path: Path, *, input_w: int = INPUT_W, input_h: int = INPUT_H) -> Tuple[Any, FishLetterboxMeta]:
    import numpy as np  # type: ignore[import-not-found]
    from PIL import Image  # type: ignore[import-not-found]

    with Image.open(path) as im:
        rgb = np.asarray(im.convert("RGB"), dtype=np.uint8)
    return preprocess_letterbox_image(rgb, input_w=input_w, input_h=input_h, is_bgr=False)


def _is_dfl_conv(spec: NodeSpec) -> bool:
    if spec.op_type != "Conv":
        return False
    if "dfl" in spec.name.lower():
        return True
    # YOLOv8 DFL 期望投影卷积特征为 1x1 卷积且单输出通道 [1, reg_max, 1, 1]。
    if spec.weight_shape is not None and len(spec.weight_shape) == 4:
        oc, ic, kh, kw = spec.weight_shape
        if oc == 1 and ic >= 4 and kh == 1 and kw == 1:
            return True
    return False


def identify_yolov8_exclude_nodes(
    nodes: Sequence[NodeSpec],
    output_names: Sequence[str],
    input_names: Sequence[str] = (),
    *,
    preset: str = "tail",
    extra_exclude: Sequence[str] = (),
) -> Dict[str, List[str]]:
    """按图拓扑从输出回溯，自动识别 YOLOv8 尾部坐标解码/DFL/类别概率敏感节点。

    不硬编码层编号（如 ``model.22``），即使上游重导出改变模块序号也能准确保护：
    - ``tail``：保护所有输出尾层 DFL/Concat/Sigmoid/Mul/Div/Sub/Add/Slice/Softmax/Reshape；
    - ``head-tail``：在 ``tail`` 基础上追加 6 个末层 1x1 检测头预测卷积（约 50 KB）；
    - ``stem-head-tail``：再追加直接消费输入图像的 Stem 首层卷积（约 1.8 KB）；
    - ``early-head-tail``：在 ``head-tail`` 基础上追加浅层前 3 个骨干模块（约 48 KB，消除 >90% 早期特征量化噪声）；
    - ``early-p3cls-head-tail``：再追加 P3 高分辨率小鱼影分类分支（约 406 KB，帕累托最优默认档）；
    - ``head-full-tail``：保护整个 Detect 检测头前缀模块 + 尾层。
    """
    valid_presets = (
        "none",
        "tail",
        "head-tail",
        "stem-head-tail",
        "early-head-tail",
        "early-p3cls-head-tail",
        "head-full-tail",
    )
    if preset not in valid_presets:
        raise ValueError(f"unsupported exclude preset '{preset}', expected one of {valid_presets}")

    producer: Dict[str, NodeSpec] = {}
    consumers: Dict[str, List[NodeSpec]] = {}
    order_index: Dict[str, int] = {}
    for idx, node in enumerate(nodes):
        if node.name:
            order_index[node.name] = idx
        for out_name in node.outputs:
            if out_name:
                producer[out_name] = node
        for inp_name in node.inputs:
            if inp_name:
                consumers.setdefault(inp_name, []).append(node)

    tail_set: set[str] = set()
    head_final_convs: set[str] = set()
    visited_tensors: set[str] = set()
    queue: List[str] = [o for o in output_names if o]

    while queue:
        tensor_name = queue.pop()
        if tensor_name in visited_tensors:
            continue
        visited_tensors.add(tensor_name)
        node = producer.get(tensor_name)
        if node is None:
            continue
        if node.op_type in TAIL_DECODE_OPS or _is_dfl_conv(node):
            if node.name:
                tail_set.add(node.name)
            for inp in node.inputs:
                if inp and inp not in visited_tensors:
                    queue.append(inp)
        elif node.op_type == "Conv":
            if node.name:
                head_final_convs.add(node.name)

    stem_convs: set[str] = set()
    input_name_set = set(input_names)
    for node in nodes:
        if node.op_type == "Conv" and node.name and any(i in input_name_set for i in node.inputs):
            stem_convs.add(node.name)

    # 从图输入按拓扑前向收集前 3 个骨干模块前缀（对应 YOLOv8 浅层 stride 2/4 特征提取，总权重约 48 KB）。
    early_prefixes: List[str] = []
    seen_fwd: set[str] = set()
    fwd_queue: List[str] = [i for i in input_names if i]
    while fwd_queue and len(early_prefixes) < 3:
        t_name = fwd_queue.pop(0)
        if t_name in seen_fwd:
            continue
        seen_fwd.add(t_name)
        for cons in consumers.get(t_name, ()):
            parts = cons.name.strip("/").split("/") if cons.name else []
            if cons.op_type == "Conv" and len(parts) >= 2:
                pref = f"/{parts[0]}/"
                if pref not in early_prefixes:
                    early_prefixes.append(pref)
                    if len(early_prefixes) >= 3:
                        break
            for out_t in cons.outputs:
                if out_t and out_t not in seen_fwd:
                    fwd_queue.append(out_t)
    early_stage_nodes = {n.name for n in nodes if n.name and any(n.name.startswith(p) for p in early_prefixes)}

    # 从输出 Concat -> 类别 Sigmoid -> 类别多尺度 Concat 的第 0 路输入（最高分辨率 P3 小目标分支）回溯分类头分支。
    p3_cls_nodes: set[str] = set()
    for out_name in output_names:
        out_node = producer.get(out_name)
        if out_node is None:
            continue
        for branch_in in out_node.inputs:
            sig_node = producer.get(branch_in)
            if sig_node is None or sig_node.op_type != "Sigmoid":
                continue
            cat_node = producer.get(sig_node.inputs[0]) if sig_node.inputs else None
            if cat_node is None or cat_node.op_type != "Concat" or not cat_node.inputs:
                continue
            cur = producer.get(cat_node.inputs[0])
            while cur is not None and cur.op_type != "Conv" and cur.inputs:
                cur = producer.get(cur.inputs[0])
            if cur is not None and cur.op_type == "Conv" and cur.name:
                parts = cur.name.strip("/").split("/")
                if len(parts) >= 3:
                    p3_prefix = f"/{parts[0]}/{parts[1]}/"
                    p3_cls_nodes |= {n.name for n in nodes if n.name.startswith(p3_prefix)}

    head_prefix_nodes: set[str] = set()
    if head_final_convs:
        # 从末层检测头卷积名提取公共首段前缀（例如 "/model.22/"）以识别完整 Detect 模块。
        first_segments = {n.split("/")[1] for n in head_final_convs if n.startswith("/") and len(n.split("/")) >= 3}
        if len(first_segments) == 1:
            prefix = f"/{next(iter(first_segments))}/"
            head_prefix_nodes = {n.name for n in nodes if n.name.startswith(prefix)}

    chosen: set[str] = set()
    if preset == "tail":
        chosen |= tail_set
    elif preset == "head-tail":
        chosen |= tail_set | head_final_convs
    elif preset == "stem-head-tail":
        chosen |= tail_set | head_final_convs | stem_convs
    elif preset == "early-head-tail":
        chosen |= tail_set | head_final_convs | early_stage_nodes
    elif preset == "early-p3cls-head-tail":
        chosen |= tail_set | head_final_convs | early_stage_nodes | p3_cls_nodes
    elif preset == "head-full-tail":
        chosen |= tail_set | head_final_convs | head_prefix_nodes

    chosen |= {n.strip() for n in extra_exclude if n and n.strip()}

    def _sort_topo(items: Iterable[str]) -> List[str]:
        return sorted(items, key=lambda n: (order_index.get(n, 10**9), n))

    return {
        "exclude_nodes": _sort_topo(chosen),
        "tail_nodes": _sort_topo(tail_set),
        "head_final_convs": _sort_topo(head_final_convs),
        "stem_convs": _sort_topo(stem_convs),
        "early_stage_nodes": _sort_topo(early_stage_nodes),
        "p3_cls_nodes": _sort_topo(p3_cls_nodes),
    }


def extract_node_specs_from_onnx(model: Any) -> Tuple[List[NodeSpec], List[str], List[str]]:
    init_shapes = {init.name: tuple(int(d) for d in init.dims) for init in model.graph.initializer}
    specs: List[NodeSpec] = []
    for node in model.graph.node:
        w_shape = init_shapes.get(node.input[1]) if (node.op_type == "Conv" and len(node.input) >= 2) else None
        specs.append(
            NodeSpec(
                name=node.name,
                op_type=node.op_type,
                inputs=tuple(node.input),
                outputs=tuple(node.output),
                weight_shape=w_shape,
            )
        )
    out_names = [o.name for o in model.graph.output]
    in_names = [i.name for i in model.graph.input if i.name not in init_shapes]
    return specs, out_names, in_names


def collect_image_paths(
    directory: Optional[Path],
    *,
    list_file: Optional[Path] = None,
    max_count: Optional[int] = None,
    seed: int = 42,
) -> List[Path]:
    """收集并确定性抽样图像路径；支持目录递归扫描或外部清单文件（禁止将私有路径写死进脚本）。"""
    found: List[Path] = []
    if list_file is not None:
        if not list_file.is_file():
            raise FileNotFoundError(f"image list file not found: {list_file}")
        for raw_line in list_file.read_text(encoding="utf-8").splitlines():
            line = raw_line.strip()
            if not line or line.startswith("#"):
                continue
            p = Path(line)
            if not p.is_absolute():
                p = (list_file.parent / p).resolve()
            if not p.is_file():
                raise FileNotFoundError(f"listed image not found: {p}")
            found.append(p)
    elif directory is not None:
        if not directory.exists():
            raise FileNotFoundError(f"image directory not found: {directory}")
        if directory.is_file():
            found = [directory]
        else:
            found = sorted(
                p for p in directory.rglob("*") if p.is_file() and p.suffix.lower() in SUPPORTED_IMAGE_EXTS
            )

    if max_count is not None and max_count > 0 and len(found) > max_count:
        # 均匀步长抽样（叠加确定性起始偏移），保证目录中不同时间段/会话都能被覆盖。
        rng = random.Random(seed)
        step = len(found) / float(max_count)
        offset = rng.uniform(0.0, step)
        indices = sorted({min(len(found) - 1, int(math.floor(offset + i * step))) for i in range(max_count)})
        # 若浮点边界导致去重后少于 max_count，则按序补齐未选索引。
        if len(indices) < max_count:
            chosen_set = set(indices)
            for idx in range(len(found)):
                if idx not in chosen_set:
                    indices.append(idx)
                    if len(indices) == max_count:
                        break
            indices.sort()
        found = [found[i] for i in indices]
    return found


def measure_zip_deflate_size(path: Path, compress_level: int = DEFAULT_ZIP_COMPRESS_LEVEL) -> Tuple[int, int]:
    """返回 ``(raw_bytes, zip_deflate_bytes)``，与 Gradle/APK 资源包打包口径一致。"""
    raw_bytes = int(path.stat().st_size)
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, mode="w", compression=zipfile.ZIP_DEFLATED, compresslevel=compress_level) as zf:
        zf.write(path, arcname=path.name)
        info = zf.getinfo(path.name)
        return raw_bytes, int(info.compress_size)


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest().lower()


def _atomic_write_text_lf(target: Path, text: str) -> None:
    normalized = text.replace("\r\n", "\n").replace("\r", "\n")
    target.parent.mkdir(parents=True, exist_ok=True)
    fd, tmp_name = tempfile.mkstemp(prefix=".tmp_", suffix=target.suffix or ".tmp", dir=str(target.parent))
    tmp_path = Path(tmp_name)
    try:
        with os.fdopen(fd, "wb") as fh:
            fh.write(normalized.encode("utf-8"))
            fh.flush()
        os.replace(str(tmp_path), str(target))
    except BaseException:
        tmp_path.unlink(missing_ok=True)
        raise


def evaluate_detection_parity(
    ref_per_frame: Sequence[Sequence[FishDetBox]],
    cand_per_frame: Sequence[Sequence[FishDetBox]],
    *,
    match_iou: float = 0.50,
    frame_scales_to_720: Optional[Sequence[float]] = None,
) -> Dict[str, Any]:
    """以 FP32 检出框为参考，统计检测一致率、IoU、框中心偏差、置信度偏移、金鱼一致率与新增误检。"""
    if len(ref_per_frame) != len(cand_per_frame):
        raise ValueError("reference and candidate frame counts differ")

    ref_total = 0
    cand_total = 0
    matched_any_cls = 0
    matched_same_cls = 0
    gold_ref_total = 0
    gold_matched_any = 0
    gold_matched_same = 0
    gold_extra_fp = 0
    extra_fp_total = 0
    extra_fp_on_empty_frames = 0
    presence_agree_frames = 0
    empty_ref_frames = 0

    ious: List[float] = []
    center_offsets_px: List[float] = []
    center_offsets_720: List[float] = []
    score_diffs_signed: List[float] = []
    score_diffs_abs: List[float] = []

    for frame_idx, (ref_boxes, cand_boxes) in enumerate(zip(ref_per_frame, cand_per_frame)):
        ref_total += len(ref_boxes)
        cand_total += len(cand_boxes)
        if not ref_boxes:
            empty_ref_frames += 1
        if bool(ref_boxes) == bool(cand_boxes):
            presence_agree_frames += 1

        for rb in ref_boxes:
            if rb.is_gold:
                gold_ref_total += 1

        # 按 IoU 降序做一对一贪心匹配（同类别优先加微弱偏置，保证同类框不被异类抢配）。
        pairs: List[Tuple[float, int, int, int]] = []
        for ri, rb in enumerate(ref_boxes):
            for ci, cb in enumerate(cand_boxes):
                iou = compute_box_iou(rb, cb)
                if iou >= match_iou:
                    same_cls = 1 if rb.class_id == cb.class_id else 0
                    pairs.append((iou, same_cls, ri, ci))
        pairs.sort(key=lambda item: (item[1], item[0]), reverse=True)

        used_ref: set[int] = set()
        used_cand: set[int] = set()
        scale_720 = frame_scales_to_720[frame_idx] if frame_scales_to_720 is not None else 1.0

        for iou, same_cls, ri, ci in pairs:
            if ri in used_ref or ci in used_cand:
                continue
            used_ref.add(ri)
            used_cand.add(ci)
            rb = ref_boxes[ri]
            cb = cand_boxes[ci]
            matched_any_cls += 1
            if same_cls:
                matched_same_cls += 1
            if rb.is_gold:
                gold_matched_any += 1
                if cb.is_gold:
                    gold_matched_same += 1
            ious.append(iou)
            rcx, rcy = 0.5 * (rb.x1 + rb.x2), 0.5 * (rb.y1 + rb.y2)
            ccx, ccy = 0.5 * (cb.x1 + cb.x2), 0.5 * (cb.y1 + cb.y2)
            dist = math.hypot(ccx - rcx, ccy - rcy)
            center_offsets_px.append(dist)
            center_offsets_720.append(dist * scale_720)
            sdiff = cb.score - rb.score
            score_diffs_signed.append(sdiff)
            score_diffs_abs.append(abs(sdiff))

        unmatched_cand = [cand_boxes[ci] for ci in range(len(cand_boxes)) if ci not in used_cand]
        extra_fp_total += len(unmatched_cand)
        if not ref_boxes:
            extra_fp_on_empty_frames += len(unmatched_cand)
        gold_extra_fp += sum(1 for cb in unmatched_cand if cb.is_gold)

    def _pct(vals: Sequence[float], p: float) -> Optional[float]:
        if not vals:
            return None
        s = sorted(vals)
        idx = min(len(s) - 1, max(0, int(math.ceil(len(s) * p)) - 1))
        return round(s[idx], 6)

    recall_same = (matched_same_cls / ref_total) if ref_total > 0 else 1.0
    precision_same = (matched_same_cls / cand_total) if cand_total > 0 else 1.0
    f1_same = (2.0 * recall_same * precision_same / (recall_same + precision_same)) if (recall_same + precision_same) > 0 else 0.0
    gold_recall = (gold_matched_same / gold_ref_total) if gold_ref_total > 0 else None
    gold_cls_agree = (gold_matched_same / gold_matched_any) if gold_matched_any > 0 else None

    return {
        "frames": len(ref_per_frame),
        "empty_ref_frames": empty_ref_frames,
        "frame_presence_agreement": round(presence_agree_frames / max(1, len(ref_per_frame)), 6),
        "match_iou_threshold": match_iou,
        "ref_total_boxes": ref_total,
        "cand_total_boxes": cand_total,
        "matched_any_class": matched_any_cls,
        "matched_same_class": matched_same_cls,
        "missed_boxes": ref_total - matched_same_cls,
        "extra_fp_total": extra_fp_total,
        "extra_fp_on_empty_frames": extra_fp_on_empty_frames,
        "detection_agreement_rate": round(recall_same, 6),
        "precision": round(precision_same, 6),
        "f1": round(f1_same, 6),
        "mean_iou": round(statistics.fmean(ious), 6) if ious else None,
        "p10_iou": _pct(ious, 0.10),
        "min_iou": round(min(ious), 6) if ious else None,
        "center_offset_mean_px": round(statistics.fmean(center_offsets_px), 4) if center_offsets_px else None,
        "center_offset_p95_px": _pct(center_offsets_px, 0.95),
        "center_offset_max_px": round(max(center_offsets_px), 4) if center_offsets_px else None,
        "center_offset_mean_720_px": round(statistics.fmean(center_offsets_720), 4) if center_offsets_720 else None,
        "score_shift_mean_signed": round(statistics.fmean(score_diffs_signed), 6) if score_diffs_signed else None,
        "score_shift_mean_abs": round(statistics.fmean(score_diffs_abs), 6) if score_diffs_abs else None,
        "score_shift_max_abs": round(max(score_diffs_abs), 6) if score_diffs_abs else None,
        "gold_ref_total": gold_ref_total,
        "gold_matched_any_class": gold_matched_any,
        "gold_matched_same_class": gold_matched_same,
        "gold_recall": round(gold_recall, 6) if gold_recall is not None else None,
        "gold_class_agreement": round(gold_cls_agree, 6) if gold_cls_agree is not None else None,
        "gold_extra_fp": gold_extra_fp,
    }


def create_ort_session(
    model_path: Path,
    *,
    threads: int = 2,
    ep_mode: str = "auto",
    optimized_model_path: Optional[Path] = None,
) -> Tuple[Any, List[str], bool]:
    """创建严格对齐 ``agent/src/ort_session.cpp:478-515`` 的 ORT 推理会话。"""
    import onnxruntime as ort  # type: ignore[import-not-found]

    eff_threads = max(1, int(threads))
    so = ort.SessionOptions()
    so.add_session_config_entry("session.intra_op.allow_spinning", "0")
    so.add_session_config_entry("session.inter_op.allow_spinning", "0")
    so.inter_op_num_threads = 1
    so.execution_mode = ort.ExecutionMode.ORT_SEQUENTIAL
    so.graph_optimization_level = ort.GraphOptimizationLevel.ORT_ENABLE_ALL
    if optimized_model_path is not None:
        optimized_model_path.parent.mkdir(parents=True, exist_ok=True)
        so.optimized_model_filepath = str(optimized_model_path)

    avail = list(ort.get_available_providers())
    has_xnnpack = "XnnpackExecutionProvider" in avail

    if ep_mode == "xnnpack" and not has_xnnpack:
        raise RuntimeError(
            f"XnnpackExecutionProvider is not compiled in this onnxruntime build (available={avail})"
        )

    use_xnnpack = ep_mode in ("auto", "xnnpack") and has_xnnpack
    if use_xnnpack:
        # 对齐 ort_session.cpp:509：XNNPACK 接管线程池时，ORT 默认池设为 1 防止双线程池争核。
        so.intra_op_num_threads = 1
        providers: List[Any] = [
            ("XnnpackExecutionProvider", {"intra_op_num_threads": str(eff_threads)}),
            "CPUExecutionProvider",
        ]
    else:
        so.intra_op_num_threads = eff_threads
        providers = ["CPUExecutionProvider"]

    sess = ort.InferenceSession(str(model_path), sess_options=so, providers=providers)
    active = list(sess.get_providers())
    return sess, active, ("XnnpackExecutionProvider" in active)


def inspect_optimized_graph_ops(model_path: Path, *, threads: int = 2, ep_mode: str = "auto") -> Dict[str, int]:
    """通过 ORT 优化落盘统计实际融合出的 ``QLinearConv`` / ``Conv`` 算子数。"""
    import onnx  # type: ignore[import-not-found]

    with tempfile.TemporaryDirectory(prefix="ort_opt_") as td:
        opt_path = Path(td) / "opt.onnx"
        _sess, _eps, _xnn = create_ort_session(model_path, threads=threads, ep_mode=ep_mode, optimized_model_path=opt_path)
        del _sess
        opt_model = onnx.load(str(opt_path))
        counts: Dict[str, int] = {}
        for node in opt_model.graph.node:
            counts[node.op_type] = counts.get(node.op_type, 0) + 1
        return dict(sorted(counts.items(), key=lambda kv: (-kv[1], kv[0])))


def benchmark_model_latency(
    model_path: Path,
    sample_tensor: Any,
    *,
    threads_list: Sequence[int] = (1, 2, 4),
    warmup_runs: int = 8,
    benchmark_runs: int = 40,
    ep_mode: str = "auto",
) -> Dict[str, Any]:
    """按给定线程数实测单帧 P50/P95/Mean 推理延迟（ms）。"""
    per_threads: Dict[str, Any] = {}
    for th in threads_list:
        sess, active_eps, xnn_on = create_ort_session(model_path, threads=th, ep_mode=ep_mode)
        in_name = sess.get_inputs()[0].name
        out_name = sess.get_outputs()[0].name
        feed = {in_name: sample_tensor}
        for _ in range(max(1, warmup_runs)):
            sess.run([out_name], feed)
        times_ms: List[float] = []
        for _ in range(max(1, benchmark_runs)):
            t0 = time.perf_counter()
            sess.run([out_name], feed)
            times_ms.append((time.perf_counter() - t0) * 1000.0)
        times_ms.sort()
        p50 = times_ms[len(times_ms) // 2]
        p95 = times_ms[min(len(times_ms) - 1, max(0, int(math.ceil(len(times_ms) * 0.95)) - 1))]
        per_threads[str(th)] = {
            "threads": int(th),
            "active_providers": active_eps,
            "xnnpack_enabled": xnn_on,
            "runs": len(times_ms),
            "p50_ms": round(p50, 3),
            "p95_ms": round(p95, 3),
            "mean_ms": round(statistics.fmean(times_ms), 3),
            "min_ms": round(times_ms[0], 3),
        }
    return per_threads


def _convert_model_fp16_weights(model: Any) -> Any:
    """将较大 FP32 权重转为 FP16 并在图首补 Cast->FP32（对齐 ``train_petit_detector.py:1134``）。"""
    import numpy as np  # type: ignore[import-not-found]
    from onnx import TensorProto, helper, numpy_helper  # type: ignore[import-not-found]

    used_names = (
        {i.name for i in model.graph.initializer}
        | {i.name for i in model.graph.input}
        | {o.name for o in model.graph.output}
    )
    for node in model.graph.node:
        used_names.update(node.input)
        used_names.update(node.output)

    new_inits = []
    cast_nodes = []
    converted: set[str] = set()
    for init in model.graph.initializer:
        if init.data_type == TensorProto.FLOAT:
            arr = numpy_helper.to_array(init)
            if arr.size >= 64 and bool(np.all(np.isfinite(arr))) and float(np.max(np.abs(arr))) <= 65000.0:
                fp16_name = init.name + "__fp16"
                while fp16_name in used_names:
                    fp16_name += "_1"
                used_names.add(fp16_name)
                converted.add(init.name)
                new_inits.append(numpy_helper.from_array(arr.astype(np.float16), name=fp16_name))
                cast_nodes.append(
                    helper.make_node("Cast", [fp16_name], [init.name], to=TensorProto.FLOAT, name=f"deq_fp16_{len(cast_nodes)}")
                )
                continue
        new_inits.append(init)

    del model.graph.initializer[:]
    model.graph.initializer.extend(new_inits)
    if converted:
        kept_inputs = [inp for inp in model.graph.input if inp.name not in converted]
        del model.graph.input[:]
        model.graph.input.extend(kept_inputs)
    old_nodes = list(model.graph.node)
    del model.graph.node[:]
    model.graph.node.extend(cast_nodes)
    model.graph.node.extend(old_nodes)
    del model.graph.value_info[:]
    return model


def _build_calib_reader(input_name: str, image_paths: Sequence[Path], input_w: int, input_h: int) -> Any:
    from onnxruntime.quantization import CalibrationDataReader  # type: ignore[import-not-found]

    class _FishCalibReader(CalibrationDataReader):
        def __init__(self) -> None:
            self._paths = list(image_paths)
            self._idx = 0

        def get_next(self) -> Optional[Dict[str, Any]]:
            if self._idx >= len(self._paths):
                return None
            tensor, _meta = load_image_letterbox(self._paths[self._idx], input_w=input_w, input_h=input_h)
            self._idx += 1
            return {input_name: tensor}

        def rewind(self) -> None:
            self._idx = 0

    return _FishCalibReader()


def quantize_fish_model(
    input_model: Path,
    output_model: Path,
    *,
    mode: str = "qdq-u8s8",
    calib_images: Sequence[Path] = (),
    exclude_preset: str = "early-p3cls-head-tail",
    extra_exclude: Sequence[str] = (),
    op_types_preset: str = "all",
    calibration_method: str = "minmax",
    per_channel: bool = True,
    target_opset: int = DEFAULT_TARGET_OPSET,
    s8_symmetric_act: bool = True,
    preprocess_graph: bool = True,
    percentile: float = 99.99,
) -> Dict[str, Any]:
    """执行 fish_det.onnx 静态 INT8 QDQ / 动态 INT8 / FP16-weights 量化并做 ONNX 图校验。"""
    import onnx  # type: ignore[import-not-found]
    from onnx import version_converter  # type: ignore[import-not-found]
    from onnxruntime.quantization import (  # type: ignore[import-not-found]
        CalibrationMethod,
        QuantFormat,
        QuantType,
        quant_pre_process,
        quantize_dynamic,
        quantize_static,
    )

    if not input_model.is_file():
        raise FileNotFoundError(f"input model not found: {input_model}")
    if mode in ("qdq-u8s8", "qdq-s8s8") and not calib_images:
        raise ValueError(f"mode '{mode}' requires at least one calibration image (--calib-dir or --calib-list)")

    output_model.parent.mkdir(parents=True, exist_ok=True)
    # 临时目录与目标文件同卷，保证 Windows/POSIX 下 os.replace 始终原子成功且不触发跨盘 WinError 17。
    with tempfile.TemporaryDirectory(prefix=".tmp_fish_quant_", dir=str(output_model.parent)) as td:
        tmp_dir = Path(td)
        model = onnx.load(str(input_model))
        orig_opset = max((o.version for o in model.opset_import if o.domain in ("", "ai.onnx")), default=12)

        if mode == "fp16-weights":
            out_proto = _convert_model_fp16_weights(model)
            tmp_out = tmp_dir / "out.onnx"
            onnx.save(out_proto, str(tmp_out))
            onnx.checker.check_model(str(tmp_out))
            os.replace(str(tmp_out), str(output_model))
            return {
                "mode": mode,
                "orig_opset": orig_opset,
                "target_opset": orig_opset,
                "exclude_preset": "none",
                "excluded_nodes": [],
                "calib_count": 0,
            }

        # QDQ 逐通道量化（QuantizeLinear/DequantizeLinear axis 属性）要求 opset >= 13。
        eff_opset = max(orig_opset, target_opset)
        work_in = tmp_dir / "upgraded.onnx"
        if eff_opset > orig_opset:
            model = version_converter.convert_version(model, eff_opset)
        onnx.save(model, str(work_in))

        prep_path = tmp_dir / "preprocessed.onnx"
        if preprocess_graph:
            # fish_det.onnx 为固定输入形状 [1,3,384,640]，跳过 sympy 符号推导以减少依赖。
            quant_pre_process(
                str(work_in),
                str(prep_path),
                skip_optimization=False,
                skip_onnx_shape=False,
                skip_symbolic_shape=True,
            )
            quant_src = prep_path
        else:
            quant_src = work_in

        prep_model = onnx.load(str(quant_src))
        specs, out_names, in_names = extract_node_specs_from_onnx(prep_model)
        excl_info = identify_yolov8_exclude_nodes(
            specs,
            out_names,
            in_names,
            preset=exclude_preset,
            extra_exclude=extra_exclude,
        )
        exclude_nodes = excl_info["exclude_nodes"]
        op_types = OP_TYPE_PRESETS[op_types_preset]
        input_name = in_names[0] if in_names else "images"

        tmp_out = tmp_dir / "quantized.onnx"
        if mode == "dynamic-u8":
            quantize_dynamic(
                model_input=str(quant_src),
                model_output=str(tmp_out),
                op_types_to_quantize=op_types,
                per_channel=per_channel,
                weight_type=QuantType.QUInt8,
                nodes_to_exclude=exclude_nodes,
            )
        elif mode in ("qdq-u8s8", "qdq-s8s8"):
            calib_map = {
                "minmax": CalibrationMethod.MinMax,
                "entropy": CalibrationMethod.Entropy,
                "percentile": CalibrationMethod.Percentile,
            }
            if calibration_method not in calib_map:
                raise ValueError(f"unsupported calibration method: {calibration_method}")

            act_type = QuantType.QUInt8 if mode == "qdq-u8s8" else QuantType.QInt8
            act_sym = False if mode == "qdq-u8s8" else bool(s8_symmetric_act)
            extra_options: Dict[str, Any] = {
                "WeightSymmetric": True,
                "ActivationSymmetric": act_sym,
                # AddQDQPairToWeight=False 让权值直接预量化为 INT8 Initializer + DequantizeLinear，
                # 既实现 ~4x 体积压缩，也直接对接 ORT CPU MLAS / XNNPACK 的 QLinearConv 融合。
                "AddQDQPairToWeight": False,
            }
            if calibration_method == "percentile":
                extra_options["CalibPercentile"] = float(percentile)

            reader = _build_calib_reader(input_name, calib_images, INPUT_W, INPUT_H)
            quantize_static(
                model_input=str(quant_src),
                model_output=str(tmp_out),
                calibration_data_reader=reader,
                quant_format=QuantFormat.QDQ,
                op_types_to_quantize=op_types,
                per_channel=per_channel,
                activation_type=act_type,
                weight_type=QuantType.QInt8,
                nodes_to_exclude=exclude_nodes,
                calibrate_method=calib_map[calibration_method],
                extra_options=extra_options,
            )
        else:
            raise ValueError(f"unsupported quantization mode: {mode}")

        onnx.checker.check_model(str(tmp_out))
        os.replace(str(tmp_out), str(output_model))

    return {
        "mode": mode,
        "orig_opset": orig_opset,
        "target_opset": eff_opset,
        "per_channel": per_channel,
        "op_types_preset": op_types_preset,
        "op_types": op_types,
        "calibration_method": calibration_method if mode.startswith("qdq") else None,
        "s8_symmetric_act": s8_symmetric_act if mode == "qdq-s8s8" else None,
        "exclude_preset": exclude_preset,
        "excluded_node_count": len(exclude_nodes),
        "excluded_nodes": exclude_nodes,
        "calib_count": len(calib_images) if mode.startswith("qdq") else 0,
    }


def evaluate_models_on_images(
    ref_model: Path,
    cand_model: Path,
    eval_images: Sequence[Path],
    *,
    conf_fish: float = DEFAULT_CONF_FISH,
    conf_gold: float = DEFAULT_CONF_GOLD,
    nms_iou: float = DEFAULT_NMS_IOU,
    match_iou: float = 0.50,
    threads: int = 4,
    ep_mode: str = "auto",
) -> Dict[str, Any]:
    """在独立验证帧上对比 FP32 与量化模型检出一致性。"""
    if not eval_images:
        raise ValueError("eval_images must not be empty")
    ref_sess, ref_eps, _ = create_ort_session(ref_model, threads=threads, ep_mode=ep_mode)
    cand_sess, cand_eps, _ = create_ort_session(cand_model, threads=threads, ep_mode=ep_mode)
    ref_in, ref_out = ref_sess.get_inputs()[0].name, ref_sess.get_outputs()[0].name
    cand_in, cand_out = cand_sess.get_inputs()[0].name, cand_sess.get_outputs()[0].name

    ref_frames: List[List[FishDetBox]] = []
    cand_frames: List[List[FishDetBox]] = []
    scales_720: List[float] = []

    for img_path in eval_images:
        tensor, meta = load_image_letterbox(img_path, input_w=INPUT_W, input_h=INPUT_H)
        ref_raw = ref_sess.run([ref_out], {ref_in: tensor})[0]
        cand_raw = cand_sess.run([cand_out], {cand_in: tensor})[0]
        ref_frames.append(decode_fish_output(ref_raw, meta, conf_fish=conf_fish, conf_gold=conf_gold, nms_iou=nms_iou))
        cand_frames.append(decode_fish_output(cand_raw, meta, conf_fish=conf_fish, conf_gold=conf_gold, nms_iou=nms_iou))
        scales_720.append(720.0 / float(max(1, meta.src_h)))

    summary = evaluate_detection_parity(ref_frames, cand_frames, match_iou=match_iou, frame_scales_to_720=scales_720)
    summary["conf_fish"] = conf_fish
    summary["conf_gold"] = conf_gold
    summary["nms_iou"] = nms_iou
    summary["ref_providers"] = ref_eps
    summary["cand_providers"] = cand_eps
    return summary


def check_runtime_dependencies() -> Dict[str, bool]:
    return {pkg: importlib.util.find_spec(pkg) is not None for pkg in ("numpy", "PIL", "onnx", "onnxruntime")}


def _parse_threads_csv(raw: str) -> List[int]:
    vals: List[int] = []
    for part in raw.split(","):
        s = part.strip()
        if not s:
            continue
        n = int(s)
        if n <= 0:
            raise ValueError(f"thread count must be positive, got {n}")
        vals.append(n)
    if not vals:
        raise ValueError("threads list must not be empty")
    return vals


def build_arg_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(
        prog="quantize_fish_det.py",
        description="离线静态 INT8 QDQ 量化 fish_det.onnx，并使用对齐移动端的 ORT 配置评估体积/速度/精度。",
    )
    p.add_argument("--input", type=Path, default=DEFAULT_INPUT_MODEL, help="输入 FP32 ONNX 路径")
    p.add_argument("-o", "--output", type=Path, default=None, help="量化输出 ONNX 路径（非 --dry-run 时必填）")
    p.add_argument(
        "--mode",
        choices=("qdq-u8s8", "qdq-s8s8", "dynamic-u8", "fp16-weights"),
        default="qdq-u8s8",
        help="量化模式（默认 qdq-u8s8：静态 QDQ QUInt8 激活 + QInt8 对称权值）",
    )
    p.add_argument("--calib-dir", type=Path, default=None, help="校准图像目录（递归扫描）")
    p.add_argument("--calib-list", type=Path, default=None, help="校准图像路径清单文件（每行一个路径）")
    p.add_argument("--max-calib", type=int, default=96, help="最大校准帧数（默认 96）")
    p.add_argument("--eval-dir", type=Path, default=None, help="独立精度验证图像目录（递归扫描）")
    p.add_argument("--eval-list", type=Path, default=None, help="独立精度验证图像路径清单文件")
    p.add_argument("--max-eval", type=int, default=0, help="最大验证帧数（0 表示全量）")
    p.add_argument(
        "--calibration-method",
        choices=("minmax", "entropy", "percentile"),
        default="minmax",
        help="静态激活校准方法（默认 minmax）",
    )
    p.add_argument("--percentile", type=float, default=99.99, help="percentile 校准百分位（默认 99.99）")
    p.add_argument(
        "--exclude-preset",
        choices=("none", "tail", "head-tail", "stem-head-tail", "early-head-tail", "early-p3cls-head-tail", "head-full-tail"),
        default="early-p3cls-head-tail",
        help="自动排除敏感浅层/小鱼分类头/尾层节点预设（默认 early-p3cls-head-tail）",
    )
    p.add_argument(
        "--extra-exclude-nodes",
        type=str,
        default="",
        help="逗号分隔的额外排除节点名（供逐层敏感度排查使用）",
    )
    p.add_argument(
        "--op-types",
        choices=tuple(OP_TYPE_PRESETS.keys()),
        default="all",
        help="参与量化的算子集预设（默认 all 端到端 INT8 融合；conv 仅卷积最高精；conv-pool 含池化拼接）",
    )
    p.add_argument("--no-per-channel", action="store_true", help="关闭权值逐通道量化（默认开启）")
    p.add_argument("--asym-s8-act", action="store_true", help="qdq-s8s8 模式下使用非对称 INT8 激活（默认对称）")
    p.add_argument("--no-preprocess", action="store_true", help="跳过 ORT quant_pre_process 图预处理")
    p.add_argument("--opset", type=int, default=DEFAULT_TARGET_OPSET, help="QDQ 目标 opset（最低 13，默认 13）")
    p.add_argument("--ep", choices=("auto", "xnnpack", "cpu"), default="auto", help="ORT EP 选择（默认 auto，对齐 ort_session.cpp）")
    p.add_argument("--threads", type=str, default="1,2,4", help="速度基准线程列表（逗号分隔，默认 1,2,4）")
    p.add_argument("--warmup-runs", type=int, default=8, help="每线程档位预热推理次数（默认 8）")
    p.add_argument("--benchmark-runs", type=int, default=40, help="每线程档位计时推理次数（0 跳过测速，默认 40）")
    p.add_argument("--conf-fish", type=float, default=DEFAULT_CONF_FISH, help="普通鱼影置信度阈值（默认 0.18）")
    p.add_argument("--conf-gold", type=float, default=DEFAULT_CONF_GOLD, help="金鱼置信度阈值（默认 0.24）")
    p.add_argument("--nms-iou", type=float, default=DEFAULT_NMS_IOU, help="每类 NMS IoU 阈值（默认 0.45）")
    p.add_argument("--match-iou", type=float, default=0.50, help="参考框与量化框匹配 IoU 阈值（默认 0.50）")
    p.add_argument("--seed", type=int, default=42, help="确定性抽样随机种子（默认 42）")
    p.add_argument("--report-json", type=Path, default=None, help="将完整 JSON 结果落盘到指定路径")
    p.add_argument("--dry-run", action="store_true", help="仅校验参数、输入、依赖与抽样数量，不执行量化")
    return p


def main(argv: Optional[Sequence[str]] = None) -> int:
    parser = build_arg_parser()
    args = parser.parse_args(argv)

    try:
        threads_list = _parse_threads_csv(args.threads)
    except ValueError as exc:
        print(f"error: invalid --threads: {exc}", file=sys.stderr)
        return 2

    extra_excl = [s.strip() for s in args.extra_exclude_nodes.split(",") if s.strip()]
    try:
        calib_paths = collect_image_paths(
            args.calib_dir,
            list_file=args.calib_list,
            max_count=args.max_calib if args.max_calib > 0 else None,
            seed=args.seed,
        )
        eval_paths = collect_image_paths(
            args.eval_dir,
            list_file=args.eval_list,
            max_count=args.max_eval if args.max_eval > 0 else None,
            seed=args.seed + 1,
        )
    except FileNotFoundError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1

    deps = check_runtime_dependencies()
    if args.dry_run:
        plan: Dict[str, Any] = {
            "dry_run": True,
            "input_exists": args.input.is_file(),
            "input_name": args.input.name,
            "output_name": args.output.name if args.output is not None else None,
            "mode": args.mode,
            "exclude_preset": args.exclude_preset,
            "extra_exclude_nodes": extra_excl,
            "op_types_preset": args.op_types,
            "calibration_method": args.calibration_method,
            "per_channel": not args.no_per_channel,
            "target_opset": args.opset,
            "ep_mode": args.ep,
            "threads": threads_list,
            "benchmark_runs": args.benchmark_runs,
            "calib_selected_count": len(calib_paths),
            "eval_selected_count": len(eval_paths),
            "thresholds": {"conf_fish": args.conf_fish, "conf_gold": args.conf_gold, "nms_iou": args.nms_iou},
            "dependencies": deps,
        }
        if args.input.is_file():
            raw_b, zip_b = measure_zip_deflate_size(args.input)
            plan["input_size"] = {"raw_bytes": raw_b, "zip_bytes": zip_b}
        out_txt = json.dumps(plan, indent=2, ensure_ascii=False)
        if args.report_json is not None:
            _atomic_write_text_lf(args.report_json, out_txt + "\n")
        print(out_txt)
        return 0

    if args.output is None:
        print("error: --output is required unless --dry-run is set", file=sys.stderr)
        return 2
    if not args.input.is_file():
        print(f"error: input model not found: {args.input}", file=sys.stderr)
        return 1

    missing = [k for k, ok in deps.items() if not ok]
    if missing:
        print(f"error: missing required packages for quantization/benchmark: {', '.join(missing)}", file=sys.stderr)
        return 2

    q_meta = quantize_fish_model(
        args.input,
        args.output,
        mode=args.mode,
        calib_images=calib_paths,
        exclude_preset=args.exclude_preset,
        extra_exclude=extra_excl,
        op_types_preset=args.op_types,
        calibration_method=args.calibration_method,
        per_channel=not args.no_per_channel,
        target_opset=args.opset,
        s8_symmetric_act=not args.asym_s8_act,
        preprocess_graph=not args.no_preprocess,
        percentile=args.percentile,
    )

    ref_raw, ref_zip = measure_zip_deflate_size(args.input)
    out_raw, out_zip = measure_zip_deflate_size(args.output)
    result: Dict[str, Any] = {
        "input_model": args.input.name,
        "output_model": args.output.name,
        "output_sha256": sha256_file(args.output),
        "quantization": q_meta,
        "size": {
            "ref_raw_bytes": ref_raw,
            "ref_zip_bytes": ref_zip,
            "out_raw_bytes": out_raw,
            "out_zip_bytes": out_zip,
            "raw_ratio": round(out_raw / max(1, ref_raw), 4),
            "zip_ratio": round(out_zip / max(1, ref_zip), 4),
            "raw_saved_bytes": ref_raw - out_raw,
            "zip_saved_bytes": ref_zip - out_zip,
        },
        "optimized_ops": inspect_optimized_graph_ops(args.output, threads=threads_list[0], ep_mode=args.ep),
    }

    if args.benchmark_runs > 0:
        import numpy as np  # type: ignore[import-not-found]

        if eval_paths:
            sample_tensor, _ = load_image_letterbox(eval_paths[0], input_w=INPUT_W, input_h=INPUT_H)
        elif calib_paths:
            sample_tensor, _ = load_image_letterbox(calib_paths[0], input_w=INPUT_W, input_h=INPUT_H)
        else:
            sample_tensor = np.full((1, 3, INPUT_H, INPUT_W), 114.0 / 255.0, dtype=np.float32)

        ref_lat = benchmark_model_latency(
            args.input,
            sample_tensor,
            threads_list=threads_list,
            warmup_runs=args.warmup_runs,
            benchmark_runs=args.benchmark_runs,
            ep_mode=args.ep,
        )
        cand_lat = benchmark_model_latency(
            args.output,
            sample_tensor,
            threads_list=threads_list,
            warmup_runs=args.warmup_runs,
            benchmark_runs=args.benchmark_runs,
            ep_mode=args.ep,
        )
        speedup: Dict[str, Any] = {}
        for th_key in ref_lat:
            r50 = ref_lat[th_key]["p50_ms"]
            c50 = cand_lat[th_key]["p50_ms"]
            speedup[th_key] = round(r50 / c50, 3) if c50 > 0 else None
        result["latency"] = {"ref": ref_lat, "quant": cand_lat, "p50_speedup": speedup}

    if eval_paths:
        result["parity"] = evaluate_models_on_images(
            args.input,
            args.output,
            eval_paths,
            conf_fish=args.conf_fish,
            conf_gold=args.conf_gold,
            nms_iou=args.nms_iou,
            match_iou=args.match_iou,
            threads=max(threads_list),
            ep_mode=args.ep,
        )

    out_txt = json.dumps(result, indent=2, ensure_ascii=False)
    if args.report_json is not None:
        _atomic_write_text_lf(args.report_json, out_txt + "\n")
    print(out_txt)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
