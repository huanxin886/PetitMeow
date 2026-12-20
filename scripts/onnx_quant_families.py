#!/usr/bin/env python3
"""三大模型族（检测/语义分割/图像分类）的规格定义、拓扑敏感层发现、前后处理与纯 stdlib 精度评估器。

纯标准库顶层导入（复用同目录 ``quantize_fish_det``），``numpy`` / ``PIL`` 均按需懒加载。
"""

from __future__ import annotations

from dataclasses import dataclass
import json
import math
from pathlib import Path
import statistics
import sys
from typing import Any, Dict, Iterable, List, Optional, Sequence, Tuple

SCRIPTS_DIR = Path(__file__).resolve().parent
if str(SCRIPTS_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPTS_DIR))

import quantize_fish_det as qfd  # noqa: E402

SEG_TAIL_OPS = frozenset(
    {"Resize", "Upsample", "Shape", "Slice", "Concat", "Constant", "Cast", "Softmax", "ArgMax", "Reshape", "Gather"}
)
SEG_ACT_OPS = frozenset({"Clip", "Relu", "LeakyRelu", "PRelu", "HardSwish"})
CLS_HEAD_OPS = frozenset({"Gemm", "MatMul", "Softmax", "ArgMax", "Cast"})
CLS_POOL_RESHAPE_OPS = frozenset({"Reshape", "Flatten", "Squeeze", "AveragePool", "GlobalAveragePool", "Constant"})
# 将 4 类 (0=none, 1=miss 空心白圈, 2=solid 实心白圈, 3=red 红叉) 折叠为 3 类（无圈/白圈/红叉）。
RETICLE_3CLASS_NAMES = ("no_circle", "white_circle", "red_cross")


@dataclass(frozen=True)
class ModelQuantSpec:
    """单模型量化与前后处理规格。"""

    model_id: str
    family: str  # "detect" | "segment" | "classify"
    input_w: int
    input_h: int
    num_classes: int
    class_names: Tuple[str, ...]
    default_exclude: str
    default_op_types: str = "all"
    default_conf: float = 0.25
    gold_conf: Optional[float] = None
    crop_square_side: int = 0
    seg_decode_mode: str = "argmax"  # "argmax" | "threshold_open"
    seg_thresholds: Tuple[Tuple[int, float], ...] = ()
    seg_open_classes: Tuple[int, ...] = ()
    reticle_crop_w: int = 192
    reticle_crop_h: int = 144


MODEL_SPECS: Dict[str, ModelQuantSpec] = {
    "fish_det": ModelQuantSpec(
        "fish_det", "detect", 640, 384, 2, ("fish", "gold_fish"), "early-p3cls-head-tail", default_conf=0.18, gold_conf=0.24
    ),
    "beachcombing_det": ModelQuantSpec(
        "beachcombing_det", "detect", 960, 544, 15, tuple(f"cls_{i}" for i in range(15)), "early-p3cls-head-tail", default_conf=0.25
    ),
    "beachcombing_det_crop": ModelQuantSpec(
        "beachcombing_det_crop", "detect", 384, 384, 15, tuple(f"cls_{i}" for i in range(15)),
        "early-p3cls-head-tail", default_conf=0.25, crop_square_side=512,
    ),
    "coastal_seg": ModelQuantSpec(
        "coastal_seg", "segment", 320, 192, 3, ("other", "ocean", "wooden_pier"), "early-head",
        seg_decode_mode="threshold_open", seg_thresholds=((1, 0.50), (2, 0.50)), seg_open_classes=(1, 2),
    ),
    "inland_seg": ModelQuantSpec(
        "inland_seg", "segment", 480, 288, 4, ("background", "white_line", "inland_water", "tilled_soil"), "shallow-decoder",
        seg_decode_mode="threshold_open", seg_thresholds=((3, 0.45), (1, 0.42), (2, 0.50)), seg_open_classes=(2, 3),
    ),
    "inland_seg_v7": ModelQuantSpec(
        "inland_seg_v7", "segment", 480, 288, 4, ("background", "white_line", "inland_water", "tilled_soil"), "shallow-decoder",
        seg_decode_mode="threshold_open", seg_thresholds=((3, 0.45), (1, 0.42), (2, 0.50)), seg_open_classes=(2, 3),
    ),
    "inland_seg_v4": ModelQuantSpec(
        "inland_seg_v4", "segment", 320, 192, 3, ("background", "white_line", "inland_water"), "early-head",
        seg_decode_mode="threshold_open", seg_thresholds=((1, 0.42), (2, 0.50)), seg_open_classes=(2,),
    ),
    "chop_tile_seg": ModelQuantSpec(
        "chop_tile_seg", "segment", 480, 288, 3, ("background", "chop_tile", "tilled_soil"), "shallow-decoder",
        seg_decode_mode="threshold_open", seg_thresholds=((1, 0.50), (2, 0.45)), seg_open_classes=(),
    ),
    "chop_viewgen_seg": ModelQuantSpec(
        "chop_viewgen_seg", "segment", 480, 288, 5,
        ("background", "white_line", "inland_water", "tilled_soil", "chop_tile"), "shallow-decoder",
        seg_decode_mode="argmax",
    ),
    "beach_seg": ModelQuantSpec(
        "beach_seg", "segment", 320, 192, 4, ("other", "deep_ocean", "shallow_shoal", "beach_sand"),
        "early6-head", seg_decode_mode="argmax",
    ),
    "reticle_cls": ModelQuantSpec(
        "reticle_cls", "classify", 96, 96, 4, ("none", "miss", "solid", "red"), "stem-head"
    ),
}

AUTO_TUNE_CANDIDATES: Dict[str, Tuple[Tuple[str, str, str], ...]] = {
    "detect": (
        ("early-p3cls-head-tail", "all", "minmax"),
        ("early-p3-head-tail", "all", "minmax"),
        ("early-p3cls-head-tail", "conv", "minmax"),
        ("early-p3-head-tail", "conv", "minmax"),
    ),
    "segment": (
        ("stem-head", "all", "minmax"),
        ("early-head", "all", "minmax"),
        ("early6-head", "all", "minmax"),
        ("early-decoder", "all", "minmax"),
        ("shallow-decoder", "all", "minmax"),
    ),
    "classify": (
        ("head", "all", "minmax"),
        ("stem-head", "all", "minmax"),
        ("stem-head", "conv", "minmax"),
    ),
}


def resolve_model_spec(model_id: Optional[str], input_path: Path, family: Optional[str]) -> ModelQuantSpec:
    """根据 ``--model-id`` 或文件名推断规格；支持未知模型通过 ``--family`` 走通用兜底。"""
    key = (model_id or input_path.stem).strip()
    if key in MODEL_SPECS:
        spec = MODEL_SPECS[key]
        if family and family != spec.family:
            raise ValueError(f"model_id '{key}' belongs to family '{spec.family}', conflicting with --family '{family}'")
        return spec
    if not family:
        raise ValueError(f"unknown model '{key}'; pass --model-id ({', '.join(MODEL_SPECS)}) or --family")
    defaults = {
        "detect": ModelQuantSpec(key, "detect", 640, 384, 1, ("obj",), "early-p3cls-head-tail"),
        "segment": ModelQuantSpec(key, "segment", 320, 192, 3, ("c0", "c1", "c2"), "early-head"),
        "classify": ModelQuantSpec(key, "classify", 96, 96, 4, ("c0", "c1", "c2", "c3"), "stem-head"),
    }
    return defaults[family]


def default_int8_filename(input_path: Path) -> str:
    """对齐 C++ ``resolve_model_variant`` 与 Kotlin ``ModelVariantScanner`` 的首选命名。"""
    stem = input_path.stem
    return f"{stem}.onnx" if stem.endswith("_int8") else f"{stem}_int8.onnx"


def _index_graph(
    nodes: Sequence[qfd.NodeSpec],
) -> Tuple[Dict[str, qfd.NodeSpec], Dict[str, List[qfd.NodeSpec]], Dict[str, int]]:
    producer: Dict[str, qfd.NodeSpec] = {}
    consumers: Dict[str, List[qfd.NodeSpec]] = {}
    order_index: Dict[str, int] = {}
    for idx, node in enumerate(nodes):
        if node.name:
            order_index[node.name] = idx
        for out_t in node.outputs:
            if out_t:
                producer[out_t] = node
        for in_t in node.inputs:
            if in_t:
                consumers.setdefault(in_t, []).append(node)
    return producer, consumers, order_index


def _sort_topo(items: Iterable[str], order_index: Dict[str, int]) -> List[str]:
    return sorted({n for n in items if n}, key=lambda n: (order_index.get(n, 10**9), n))


def detect_builtin_input_norm(nodes: Sequence[qfd.NodeSpec], input_names: Sequence[str]) -> Dict[str, Any]:
    """探测图入口是否内置 ``Sub -> Div`` 归一化（避免对 RGB ``/255`` 输入重复归一化）。"""
    _prod, consumers, order_index = _index_graph(nodes)
    norm_nodes: List[str] = []
    saw_sub = False
    saw_div = False
    frontier = [t for t in input_names if t]
    visited: set[str] = set()
    # 仅沿入口前 4 跳跟踪，避免将深层特征中的减法/缩放误判为输入归一化。
    for _ in range(4):
        next_frontier: List[str] = []
        for tensor in frontier:
            if tensor in visited:
                continue
            visited.add(tensor)
            for cons in consumers.get(tensor, ()):
                if cons.op_type in ("Cast", "Sub", "Div"):
                    saw_sub = saw_sub or (cons.op_type == "Sub")
                    saw_div = saw_div or (cons.op_type == "Div")
                    if cons.op_type in ("Sub", "Div") and cons.name:
                        norm_nodes.append(cons.name)
                    next_frontier.extend(o for o in cons.outputs if o)
        frontier = next_frontier
        if not frontier:
            break
    return {"has_builtin_sub_div": bool(saw_sub and saw_div), "norm_nodes": _sort_topo(norm_nodes, order_index)}


def identify_detect_exclude_nodes(
    nodes: Sequence[qfd.NodeSpec],
    output_names: Sequence[str],
    input_names: Sequence[str] = (),
    *,
    preset: str = "early-p3cls-head-tail",
    extra_exclude: Sequence[str] = (),
) -> Dict[str, List[str]]:
    """检测族敏感层自动发现，在 ``quantize_fish_det`` 基础上追加 ``early-p3-head-tail`` 预设。"""
    if preset != "early-p3-head-tail":
        return qfd.identify_yolov8_exclude_nodes(
            nodes, output_names, input_names, preset=preset, extra_exclude=extra_exclude
        )
    base = qfd.identify_yolov8_exclude_nodes(
        nodes, output_names, input_names, preset="early-p3cls-head-tail", extra_exclude=extra_exclude
    )
    _producer, _consumers, order_index = _index_graph(nodes)
    p3_box_nodes: set[str] = set()
    for head_conv in base["head_final_convs"]:
        parts = head_conv.strip("/").split("/")
        if len(parts) >= 3 and parts[1].endswith(".0"):
            pref = f"/{parts[0]}/{parts[1]}/"
            p3_box_nodes |= {n.name for n in nodes if n.name.startswith(pref)}
    res = dict(base)
    res["p3_box_nodes"] = _sort_topo(p3_box_nodes, order_index)
    res["exclude_nodes"] = _sort_topo(set(base["exclude_nodes"]) | p3_box_nodes, order_index)
    return res


def identify_segment_exclude_nodes(
    nodes: Sequence[qfd.NodeSpec],
    output_names: Sequence[str],
    input_names: Sequence[str] = (),
    *,
    preset: str = "early-head",
    extra_exclude: Sequence[str] = (),
) -> Dict[str, Any]:
    """语义分割族非硬编码拓扑保护：自动识别内置 Sub/Div、浅层、FPN 解码器、深度卷积与尾层上采样。"""
    valid = ("none", "tail", "stem-head", "early-head", "early6-head", "early-decoder", "shallow-decoder", "early-dw-head")
    if preset not in valid:
        raise ValueError(f"unsupported segment exclude preset '{preset}', expected one of {valid}")

    producer, consumers, order_index = _index_graph(nodes)
    node_by_name = {n.name: n for n in nodes if n.name}
    norm_info = detect_builtin_input_norm(nodes, input_names)
    norm_set = set(norm_info["norm_nodes"])

    early_convs: List[str] = []
    seen_fwd: set[str] = set()
    fwd_q = [t for t in input_names if t]
    while fwd_q and len(early_convs) < 6:
        tensor = fwd_q.pop(0)
        if tensor in seen_fwd:
            continue
        seen_fwd.add(tensor)
        for cons in consumers.get(tensor, ()):
            if cons.op_type == "Conv" and cons.name and cons.name not in early_convs:
                early_convs.append(cons.name)
                if len(early_convs) >= 6:
                    break
            fwd_q.extend(o for o in cons.outputs if o and o not in seen_fwd)
    stem_convs = set(early_convs[:1])
    early3_convs = set(early_convs[:3])
    early6_convs = set(early_convs[:6])

    tail_set: set[str] = set()
    head_final_convs: set[str] = set()
    seen_bwd: set[str] = set()
    bwd_q = [o for o in output_names if o]
    while bwd_q:
        tensor = bwd_q.pop()
        if tensor in seen_bwd:
            continue
        seen_bwd.add(tensor)
        node = producer.get(tensor)
        if node is None:
            continue
        if node.op_type in SEG_TAIL_OPS:
            if node.name:
                tail_set.add(node.name)
            bwd_q.extend(i for i in node.inputs if i and i not in seen_bwd)
        elif node.op_type == "Conv" and node.name:
            head_final_convs.add(node.name)

    head_prev_convs: set[str] = set()
    for hc_name in head_final_convs:
        hc_node = node_by_name.get(hc_name)
        if hc_node is None:
            continue
        q_prev = [i for i in hc_node.inputs if i]
        seen_p: set[str] = set()
        while q_prev:
            t = q_prev.pop()
            if t in seen_p:
                continue
            seen_p.add(t)
            pn = producer.get(t)
            if pn is None:
                continue
            if pn.op_type == "Conv" and pn.name:
                head_prev_convs.add(pn.name)
            elif pn.op_type in ("Relu", "Clip", "Add", "Concat", "Resize", "BatchNormalization"):
                q_prev.extend(i for i in pn.inputs if i and i not in seen_p)

    # 非硬编码定位 FPN/Multi-scale 解码器：编码器阶段无上采样，首个 Resize/Upsample 及其侧向 1x1 卷积至输出均为解码器。
    upsample_indices = [idx for idx, n in enumerate(nodes) if n.op_type in ("Resize", "Upsample")]
    decoder_nodes: set[str] = set()
    if upsample_indices:
        first_up = min(upsample_indices)
        decoder_nodes = {n.name for idx, n in enumerate(nodes) if idx >= first_up and n.name}
        # 补齐直接馈入解码器的 1x1 侧向投影卷积（如 lat4/lat32，拓扑序略早于首个 Resize）。
        for n in nodes[first_up:]:
            for inp in n.inputs:
                pn = producer.get(inp)
                if (
                    pn is not None
                    and pn.op_type == "Conv"
                    and pn.name
                    and pn.weight_shape is not None
                    and len(pn.weight_shape) == 4
                    and pn.weight_shape[2] == 1
                    and pn.weight_shape[3] == 1
                ):
                    decoder_nodes.add(pn.name)
    else:
        decoder_nodes = head_final_convs | head_prev_convs | tail_set

    depthwise_convs = {
        n.name
        for n in nodes
        if n.op_type == "Conv"
        and n.name
        and n.weight_shape is not None
        and len(n.weight_shape) == 4
        and n.weight_shape[1] == 1
        and (n.weight_shape[2] > 1 or n.weight_shape[3] > 1)
    }

    def _with_following_acts(names: Iterable[str]) -> set[str]:
        # 排除 Conv 时连带保护紧随的 Clip(ReLU6)/Relu，防止在未截断的负激活峰上插 QuantizeLinear 导致精度骤降。
        out = set(names)
        for nm in list(out):
            nd = node_by_name.get(nm)
            if nd is None or nd.op_type != "Conv":
                continue
            for out_t in nd.outputs:
                for cons in consumers.get(out_t, ()):
                    if cons.op_type in SEG_ACT_OPS and cons.name:
                        out.add(cons.name)
        return out

    # 高分辨率浅层前缀（拓扑序前 27 个 Conv 及其中间激活/残差 Add，不切入深层大通道瓶颈，保护细白线空间特征）。
    shallow_prefix: set[str] = set()
    shallow_conv_seen = 0
    for n in nodes:
        if n.op_type == "Conv":
            shallow_conv_seen += 1
            if shallow_conv_seen > 27:
                break
        if n.name:
            shallow_prefix.add(n.name)

    chosen: set[str] = set()
    if preset == "tail":
        chosen |= norm_set | tail_set
    elif preset == "stem-head":
        chosen |= _with_following_acts(norm_set | stem_convs | head_final_convs | tail_set)
    elif preset == "early-head":
        chosen |= _with_following_acts(norm_set | early3_convs | head_final_convs | head_prev_convs | tail_set)
    elif preset == "early6-head":
        chosen |= _with_following_acts(norm_set | early6_convs | head_final_convs | head_prev_convs | tail_set)
    elif preset == "early-decoder":
        chosen |= _with_following_acts(norm_set | early6_convs | decoder_nodes | tail_set)
    elif preset == "shallow-decoder":
        chosen |= _with_following_acts(norm_set | shallow_prefix | decoder_nodes | tail_set)
    elif preset == "early-dw-head":
        chosen |= _with_following_acts(norm_set | early3_convs | head_final_convs | head_prev_convs | depthwise_convs | tail_set)
    chosen |= {n.strip() for n in extra_exclude if n and n.strip()}

    return {
        "exclude_nodes": _sort_topo(chosen, order_index),
        "has_builtin_sub_div": norm_info["has_builtin_sub_div"],
        "norm_nodes": norm_info["norm_nodes"],
        "stem_convs": _sort_topo(stem_convs, order_index),
        "early_convs": _sort_topo(early3_convs, order_index),
        "head_final_convs": _sort_topo(head_final_convs, order_index),
        "head_prev_convs": _sort_topo(head_prev_convs, order_index),
        "decoder_nodes": _sort_topo(decoder_nodes, order_index),
        "depthwise_convs": _sort_topo(depthwise_convs, order_index),
        "tail_nodes": _sort_topo(tail_set, order_index),
    }


def identify_classify_exclude_nodes(
    nodes: Sequence[qfd.NodeSpec],
    output_names: Sequence[str],
    input_names: Sequence[str] = (),
    *,
    preset: str = "stem-head",
    extra_exclude: Sequence[str] = (),
) -> Dict[str, Any]:
    """图像分类族敏感层发现：保护输出 logits 分类头（Gemm/MatMul + 尾池化/Reshape），可选保护输入 stem。"""
    valid = ("none", "head", "stem-head")
    if preset not in valid:
        raise ValueError(f"unsupported classify exclude preset '{preset}', expected one of {valid}")

    producer, consumers, order_index = _index_graph(nodes)
    norm_info = detect_builtin_input_norm(nodes, input_names)
    norm_set = set(norm_info["norm_nodes"])

    stem_convs: set[str] = set()
    fwd_q = [t for t in input_names if t]
    seen_f: set[str] = set()
    while fwd_q and not stem_convs:
        tensor = fwd_q.pop(0)
        if tensor in seen_f:
            continue
        seen_f.add(tensor)
        for cons in consumers.get(tensor, ()):
            if cons.op_type == "Conv" and cons.name:
                stem_convs.add(cons.name)
                break
            fwd_q.extend(o for o in cons.outputs if o and o not in seen_f)

    head_nodes: set[str] = set()
    bwd_q = [o for o in output_names if o]
    seen_b: set[str] = set()
    while bwd_q:
        tensor = bwd_q.pop()
        if tensor in seen_b:
            continue
        seen_b.add(tensor)
        node = producer.get(tensor)
        if node is None:
            continue
        if node.op_type in CLS_HEAD_OPS or node.op_type in CLS_POOL_RESHAPE_OPS:
            if node.name:
                head_nodes.add(node.name)
            bwd_q.extend(i for i in node.inputs if i and i not in seen_b)

    chosen: set[str] = set()
    if preset == "head":
        chosen |= norm_set | head_nodes
    elif preset == "stem-head":
        chosen |= norm_set | stem_convs | head_nodes
    chosen |= {n.strip() for n in extra_exclude if n and n.strip()}

    return {
        "exclude_nodes": _sort_topo(chosen, order_index),
        "has_builtin_sub_div": norm_info["has_builtin_sub_div"],
        "norm_nodes": norm_info["norm_nodes"],
        "stem_convs": _sort_topo(stem_convs, order_index),
        "head_nodes": _sort_topo(head_nodes, order_index),
    }


def resize_area_exact_numpy(img_u8: Any, dst_w: int, dst_h: int) -> Any:
    """精确复现 ``agent/src/image.cpp:90-161`` 的像素面积加权下采样（对齐 ``cv::INTER_AREA``）。"""
    import numpy as np  # type: ignore[import-not-found]

    src = np.asarray(img_u8, dtype=np.uint8)
    sh, sw = int(src.shape[0]), int(src.shape[1])
    if sw == dst_w and sh == dst_h:
        return src.copy()
    if dst_w >= sw and dst_h >= sh:
        return qfd.resize_bilinear_exact_numpy(src, dst_w, dst_h)

    def _span_matrix(src_len: int, dst_len: int) -> Any:
        scale = float(src_len) / float(dst_len)
        mat = np.zeros((dst_len, src_len), dtype=np.float64)
        for i in range(dst_len):
            f0, f1 = i * scale, min(float(src_len), (i + 1) * scale)
            s0 = max(0, min(src_len - 1, int(math.floor(f0))))
            s1 = max(s0 + 1, min(src_len, int(math.ceil(f1))))
            wsum = 0.0
            for s in range(s0, s1):
                ov = max(0.0, min(f1, float(s + 1)) - max(f0, float(s)))
                mat[i, s] = ov
                wsum += ov
            if wsum > 0.0:
                mat[i, s0:s1] /= wsum
            else:
                mat[i, s0] = 1.0
        return mat

    my, mx = _span_matrix(sh, dst_h), _span_matrix(sw, dst_w)
    tmp = np.tensordot(my, src.astype(np.float64), axes=([1], [0]))
    out = np.tensordot(tmp, mx.T, axes=([1], [0])).transpose(0, 2, 1)
    return np.clip(np.floor(out + 0.5), 0.0, 255.0).astype(np.uint8)


def extract_crop_replicate_numpy(
    rgb_u8: Any, cx: int, cy: int, *, base_w: int = 192, base_h: int = 144, ui_scale: float = 1.0, vertical_scale: float = 1.0
) -> Any:
    """对齐 ``ReticleClassifierAI::extract_crop_replicate`` 的边界复制裁窗。"""
    import numpy as np  # type: ignore[import-not-found]

    arr = np.asarray(rgb_u8, dtype=np.uint8)
    h, w = int(arr.shape[0]), int(arr.shape[1])
    u_s = ui_scale if (math.isfinite(ui_scale) and ui_scale > 0.0) else 1.0
    v_s = max(0.5, min(1.5, vertical_scale if math.isfinite(vertical_scale) else 1.0))
    crop_w = max(32, int(math.floor(float(base_w) * u_s + 0.5)))
    crop_h = max(32, int(math.floor(float(base_h) * u_s * v_s + 0.5)))
    x0, y0 = int(cx) - crop_w // 2, int(cy) - crop_h // 2
    xs = np.clip(np.arange(x0, x0 + crop_w, dtype=np.int64), 0, w - 1)
    ys = np.clip(np.arange(y0, y0 + crop_h, dtype=np.int64), 0, h - 1)
    return arr[np.ix_(ys, xs)]


def morph_open_cross3_numpy(mask_bool: Any) -> Any:
    """严格对齐 ``CoastalSegmenterAI::morph_open_cross3`` 的 4-邻域十字核开运算。"""
    import numpy as np  # type: ignore[import-not-found]

    m = np.asarray(mask_bool, dtype=bool)
    h, w = m.shape
    if h == 0 or w == 0:
        return m.copy()
    # 腐蚀越界视为前景（不削掉贴屏边的海岸线），膨胀越界视为背景。
    up = np.vstack([m[:1, :], m[:-1, :]])
    dn = np.vstack([m[1:, :], m[-1:, :]])
    lt = np.hstack([np.ones((h, 1), dtype=bool), m[:, :-1]])
    rt = np.hstack([m[:, 1:], np.ones((h, 1), dtype=bool)])
    eroded = m & up & dn & lt & rt
    e_up = np.vstack([np.zeros((1, w), dtype=bool), eroded[:-1, :]])
    e_dn = np.vstack([eroded[1:, :], np.zeros((1, w), dtype=bool)])
    e_lt = np.hstack([np.zeros((h, 1), dtype=bool), eroded[:, :-1]])
    e_rt = np.hstack([eroded[:, 1:], np.zeros((h, 1), dtype=bool)])
    return eroded | e_up | e_dn | e_lt | e_rt


def load_sample_entries(
    directory: Optional[Path],
    *,
    list_file: Optional[Path] = None,
    crop_manifest: Optional[Path] = None,
    max_count: Optional[int] = None,
    seed: int = 42,
) -> List[Dict[str, Any]]:
    """统一加载图像路径或带裁窗坐标的 JSON 样本清单（供 ``reticle_cls`` 等复用）。"""
    if crop_manifest is not None:
        if not crop_manifest.is_file():
            raise FileNotFoundError(f"crop manifest not found: {crop_manifest}")
        raw = json.loads(crop_manifest.read_text(encoding="utf-8"))
        items = raw["samples"] if isinstance(raw, dict) and "samples" in raw else raw
        if not isinstance(items, list):
            raise ValueError(f"invalid crop manifest structure: {crop_manifest}")
        entries: List[Dict[str, Any]] = []
        for item in items:
            p = Path(item["path"])
            if not p.is_absolute():
                p = (crop_manifest.parent / p).resolve()
            if not p.is_file():
                raise FileNotFoundError(f"manifest image not found: {p}")
            entry = dict(item)
            entry["path"] = p
            entries.append(entry)
        if max_count is not None and max_count > 0 and len(entries) > max_count:
            step = len(entries) / float(max_count)
            entries = [entries[min(len(entries) - 1, int(math.floor(i * step)))] for i in range(max_count)]
        return entries

    paths = qfd.collect_image_paths(directory, list_file=list_file, max_count=max_count, seed=seed)
    return [{"path": p} for p in paths]


def preprocess_sample_for_spec(entry: Dict[str, Any], spec: ModelQuantSpec) -> Tuple[Any, Dict[str, Any]]:
    """按模型族精确预处理单样本，返回 ``(nchw_fp32_tensor, meta_dict)``。"""
    import numpy as np  # type: ignore[import-not-found]
    from PIL import Image  # type: ignore[import-not-found]

    with Image.open(entry["path"]) as im:
        rgb = np.asarray(im.convert("RGB"), dtype=np.uint8)
    sh, sw = int(rgb.shape[0]), int(rgb.shape[1])

    if spec.family == "detect":
        if spec.crop_square_side > 0 and (sw > spec.crop_square_side or sh > spec.crop_square_side):
            side = max(128, min(spec.crop_square_side, sw, sh))
            cx, cy = float(entry.get("cx", sw * 0.5)), float(entry.get("cy", sh * 0.5))
            x0 = max(0, min(sw - side, int(round(cx - side * 0.5))))
            y0 = max(0, min(sh - side, int(round(cy - side * 0.5))))
            rgb = rgb[y0 : y0 + side, x0 : x0 + side]
        tensor, lb = qfd.preprocess_letterbox_image(rgb, input_w=spec.input_w, input_h=spec.input_h, is_bgr=False)
        return tensor, {"letterbox": lb, "src_w": lb.src_w, "src_h": lb.src_h}

    inv255 = np.float32(1.0) / np.float32(255.0)
    if spec.family == "segment":
        # 三套分割模型图内均自带 ImageNet Sub/Div，此处仅做 INTER_AREA 缩放与 RGB /255。
        resized = resize_area_exact_numpy(rgb, spec.input_w, spec.input_h)
        return (resized.transpose(2, 0, 1).astype(np.float32) * inv255)[None, ...], {"src_w": sw, "src_h": sh}

    if spec.family == "classify":
        if "cx" in entry and "cy" in entry:
            crop = extract_crop_replicate_numpy(
                rgb, int(round(float(entry["cx"]))), int(round(float(entry["cy"]))),
                base_w=spec.reticle_crop_w, base_h=spec.reticle_crop_h,
                ui_scale=float(entry.get("ui_scale", 1.0)), vertical_scale=float(entry.get("vertical_scale", 1.0)),
            )
        else:
            crop = rgb
        resized = resize_area_exact_numpy(crop, spec.input_w, spec.input_h)
        return (resized.transpose(2, 0, 1).astype(np.float32) * inv255)[None, ...], {"src_w": sw, "src_h": sh}

    raise ValueError(f"unsupported family: {spec.family}")


def decode_yolo_output(
    raw_output: Any,
    meta: qfd.FishLetterboxMeta,
    *,
    num_classes: int,
    conf_default: float = 0.25,
    gold_conf: Optional[float] = None,
    nms_iou: float = 0.45,
) -> List[qfd.FishDetBox]:
    """通用 YOLOv8 输出解码（支持 2 类鱼影双阈值与多类统一阈值）。"""
    if num_classes == 2 and gold_conf is not None:
        return qfd.decode_fish_output(raw_output, meta, conf_fish=conf_default, conf_gold=gold_conf, nms_iou=nms_iou)
    import numpy as np  # type: ignore[import-not-found]

    a = np.asarray(raw_output, dtype=np.float64)
    if a.ndim == 3 and a.shape[0] == 1:
        a = a[0]
    if a.ndim != 2:
        return []
    expected_attrs = 4 + num_classes
    if a.shape[0] == expected_attrs and a.shape[1] != expected_attrs:
        mat = a
    elif a.shape[1] == expected_attrs and a.shape[0] != expected_attrs:
        mat = a.T
    else:
        mat = a if a.shape[0] <= a.shape[1] else a.T
    if mat.shape[0] < 5 or mat.shape[1] == 0:
        return []

    scores = mat[4:, :]
    safe = np.where(np.isfinite(scores), scores, -np.inf)
    best_cls = np.argmax(safe, axis=0)
    best_score = safe[best_cls, np.arange(mat.shape[1])]
    keep = np.flatnonzero((best_score >= conf_default) & (best_score <= 1.0))
    if keep.size == 0:
        return []

    inv_scale, max_x, max_y = 1.0 / meta.scale, float(meta.src_w), float(meta.src_h)
    cands: List[qfd.FishDetBox] = []
    for i in keep.tolist():
        box = qfd._anchor_to_box(
            float(mat[0, i]), float(mat[1, i]), float(mat[2, i]), float(mat[3, i]),
            float(best_score[i]), int(best_cls[i]), False, meta, inv_scale, max_x, max_y,
        )
        if box is not None:
            cands.append(box)
    return qfd.nms_per_class(cands, nms_iou)


def decode_segment_logits_numpy(raw_logits: Any, spec: ModelQuantSpec) -> Tuple[Any, Dict[str, Any]]:
    """解码分割 logits 为 ``argmax`` 标签图与生产阈值后处理标签图。"""
    import numpy as np  # type: ignore[import-not-found]

    logits = np.asarray(raw_logits, dtype=np.float64)
    if logits.ndim == 4:
        logits = logits[0]
    shifted = logits - np.max(logits, axis=0, keepdims=True)
    ex = np.exp(shifted)
    probs = ex / np.maximum(np.sum(ex, axis=0, keepdims=True), 1e-12)
    argmax_mask = np.argmax(logits, axis=0).astype(np.int64)
    if spec.seg_decode_mode == "argmax":
        return argmax_mask, {"argmax_mask": argmax_mask, "probs": probs}

    prod_mask = np.zeros(argmax_mask.shape, dtype=np.int64)
    open_set = set(spec.seg_open_classes)
    for cls_id, thr in spec.seg_thresholds:
        m = probs[cls_id] >= float(thr)
        if cls_id in open_set:
            m = morph_open_cross3_numpy(m)
        prod_mask[m] = cls_id
    return prod_mask, {"argmax_mask": argmax_mask, "probs": probs}


def evaluate_segmentation_parity(
    ref_masks: Sequence[Sequence[int]],
    cand_masks: Sequence[Sequence[int]],
    *,
    num_classes: int,
    class_names: Optional[Sequence[str]] = None,
    frame_names: Optional[Sequence[str]] = None,
) -> Dict[str, Any]:
    """纯 stdlib 累计混淆矩阵，输出 per-class IoU / mIoU / 像素一致率与逐帧占比偏差。"""
    if len(ref_masks) != len(cand_masks) or not ref_masks:
        raise ValueError("ref_masks and cand_masks must have the same non-zero length")
    names = list(class_names) if class_names else [f"cls_{c}" for c in range(num_classes)]
    cm = [[0] * num_classes for _ in range(num_classes)]
    per_frame: List[Dict[str, Any]] = []
    max_ratio_diff = 0.0

    for idx, (rm, pm) in enumerate(zip(ref_masks, cand_masks)):
        if len(rm) != len(pm) or not rm:
            raise ValueError(f"mask length mismatch at frame {idx}")
        total = len(rm)
        ref_cnt, cand_cnt, agree = [0] * num_classes, [0] * num_classes, 0
        for r_val, p_val in zip(rm, pm):
            r, p = int(r_val), int(p_val)
            cm[r][p] += 1
            ref_cnt[r] += 1
            cand_cnt[p] += 1
            if r == p:
                agree += 1
        ref_ratios = {names[c]: round(ref_cnt[c] / total, 6) for c in range(num_classes)}
        cand_ratios = {names[c]: round(cand_cnt[c] / total, 6) for c in range(num_classes)}
        diffs = {names[c]: round(cand_ratios[names[c]] - ref_ratios[names[c]], 6) for c in range(num_classes)}
        max_ratio_diff = max(max_ratio_diff, max(abs(v) for v in diffs.values()))
        per_frame.append({
            "frame": frame_names[idx] if frame_names else f"frame_{idx}",
            "pixel_agreement": round(agree / total, 6),
            "ref_ratios": ref_ratios, "cand_ratios": cand_ratios, "ratio_diff": diffs,
        })

    total_px = sum(sum(row) for row in cm)
    total_agree = sum(cm[c][c] for c in range(num_classes))
    per_class_iou: Dict[str, Optional[float]] = {}
    present_ious: List[float] = []
    for c in range(num_classes):
        tp = cm[c][c]
        union = tp + sum(cm[r][c] for r in range(num_classes)) - tp + sum(cm[c][p] for p in range(num_classes)) - tp
        if union > 0:
            iou = round(tp / union, 6)
            per_class_iou[names[c]] = iou
            present_ious.append(iou)
        else:
            per_class_iou[names[c]] = None

    return {
        "frames": len(ref_masks),
        "total_pixels": total_px,
        "pixel_agreement": round(total_agree / max(1, total_px), 6),
        "miou_present_classes": round(statistics.fmean(present_ious), 6) if present_ious else None,
        "per_class_iou": per_class_iou,
        "max_frame_ratio_abs_diff": round(max_ratio_diff, 6),
        "confusion_matrix": cm,
        "per_frame": per_frame,
    }


def decode_classify_logits_pure(logits: Sequence[float]) -> Tuple[int, List[float]]:
    """对齐 ``ReticleClassifierAI::decode_logits`` 的数值稳定 softmax。"""
    vals = [float(v) for v in logits]
    if not vals or not all(math.isfinite(v) for v in vals):
        raise ValueError("non-finite classification logits")
    m = max(vals)
    ex = [math.exp(v - m) for v in vals]
    denom = max(sum(ex), 1e-8)
    probs = [e / denom for e in ex]
    return max(range(len(probs)), key=lambda i: probs[i]), probs


def evaluate_classification_parity(
    ref_logits_list: Sequence[Sequence[float]],
    cand_logits_list: Sequence[Sequence[float]],
    *,
    class_names: Sequence[str] = ("none", "miss", "solid", "red"),
) -> Dict[str, Any]:
    """输出 top-1 一致率、最大/均值概率偏差、完整混淆矩阵及 3 类（无圈/白圈/红叉）混淆矩阵。"""
    if len(ref_logits_list) != len(cand_logits_list) or not ref_logits_list:
        raise ValueError("ref and cand logits lists must have the same non-zero length")
    k = len(class_names)
    cm, cm3 = [[0] * k for _ in range(k)], [[0] * 3 for _ in range(3)]
    top1_agree, top1_agree_3cls, max_prob_diff = 0, 0, 0.0
    mean_prob_diffs: List[float] = []

    def _to_3cls(idx: int) -> int:
        return 1 if idx in (1, 2) else (2 if idx == 3 else 0)

    for rl, cl in zip(ref_logits_list, cand_logits_list):
        r_idx, r_probs = decode_classify_logits_pure(rl)
        c_idx, c_probs = decode_classify_logits_pure(cl)
        cm[r_idx][c_idx] += 1
        top1_agree += int(r_idx == c_idx)
        if k == 4:
            r3, c3 = _to_3cls(r_idx), _to_3cls(c_idx)
            cm3[r3][c3] += 1
            top1_agree_3cls += int(r3 == c3)
        diffs = [abs(a - b) for a, b in zip(r_probs, c_probs)]
        max_prob_diff = max(max_prob_diff, max(diffs))
        mean_prob_diffs.append(statistics.fmean(diffs))

    n = len(ref_logits_list)
    res: Dict[str, Any] = {
        "samples": n,
        "class_names": list(class_names),
        "top1_agreement": round(top1_agree / n, 6),
        "max_prob_abs_diff": round(max_prob_diff, 6),
        "mean_prob_abs_diff": round(statistics.fmean(mean_prob_diffs), 6),
        "confusion_matrix": cm,
    }
    if k == 4:
        res["three_class_names"] = list(RETICLE_3CLASS_NAMES)
        res["three_class_top1_agreement"] = round(top1_agree_3cls / n, 6)
        res["three_class_confusion_matrix"] = cm3
    return res


def meets_parity_gate(family: str, parity: Dict[str, Any]) -> Tuple[bool, float]:
    """判定量化精度是否达到自动调优早停门禁，返回 ``(passed, primary_score)``。"""
    if family == "detect":
        rec = float(parity.get("detection_agreement_rate", 0.0) or 0.0)
        f1 = float(parity.get("f1", 0.0) or 0.0)
        gold_rec = parity.get("gold_recall")
        gold_ok = (gold_rec is None) or (float(gold_rec) >= 0.999)
        return (rec >= 0.95 and f1 >= 0.95 and gold_ok), round(0.5 * rec + 0.5 * f1, 6)
    if family == "segment":
        miou = float(parity.get("miou_present_classes", 0.0) or 0.0)
        pix = float(parity.get("pixel_agreement", 0.0) or 0.0)
        return (miou >= 0.96 and pix >= 0.985), round(0.6 * miou + 0.4 * pix, 6)
    if family == "classify":
        top1 = float(parity.get("top1_agreement", 0.0) or 0.0)
        max_diff = float(parity.get("max_prob_abs_diff", 1.0) or 1.0)
        return (top1 >= 0.99 and max_diff <= 0.05), round(top1 - 0.1 * max_diff, 6)
    return False, 0.0
