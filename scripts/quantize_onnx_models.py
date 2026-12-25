#!/usr/bin/env python3
"""全模型统一静态 INT8 QDQ 量化与精度/速度/体积验收 CLI。

纯标准库顶层导入：仅复用同目录纯 stdlib 模块 ``quantize_fish_det`` 与
``onnx_quant_families``，所有重量级依赖（``numpy`` / ``PIL`` / ``onnx`` /
``onnxruntime``）均在执行期按需懒加载。默认采用 ARM64/x86_64 MLAS 友好的
``qdq-u8s8``（``QUInt8`` 非对称激活 + ``QInt8`` 逐通道对称权值）。
"""

from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import statistics
import sys
import tempfile
from typing import Any, Dict, List, Optional, Sequence, Tuple

SCRIPTS_DIR = Path(__file__).resolve().parent
if str(SCRIPTS_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPTS_DIR))

from _common import build_sequence_calib_reader  # noqa: E402
import quantize_fish_det as qfd  # noqa: E402
from onnx_quant_families import (  # noqa: E402
    AUTO_TUNE_CANDIDATES,
    MODEL_SPECS,
    RETICLE_3CLASS_NAMES,
    ModelQuantSpec,
    decode_classify_logits_pure,
    decode_segment_logits_numpy,
    decode_yolo_output,
    default_int8_filename,
    detect_builtin_input_norm,
    evaluate_classification_parity,
    evaluate_segmentation_parity,
    extract_crop_replicate_numpy,
    identify_classify_exclude_nodes,
    identify_detect_exclude_nodes,
    identify_segment_exclude_nodes,
    load_sample_entries,
    meets_parity_gate,
    morph_open_cross3_numpy,
    preprocess_sample_for_spec,
    resize_area_exact_numpy,
    resolve_model_spec,
)

__all__ = [
    "AUTO_TUNE_CANDIDATES",
    "MODEL_SPECS",
    "RETICLE_3CLASS_NAMES",
    "ModelQuantSpec",
    "analyze_int8_weight_avx2_pair_risk",
    "build_arg_parser",
    "build_avx2_saturation_warning",
    "canonicalize_fp16_model_to_fp32",
    "check_dataset_hygiene",
    "decode_classify_logits_pure",
    "decode_segment_logits_numpy",
    "decode_yolo_output",
    "default_int8_filename",
    "detect_builtin_input_norm",
    "evaluate_classification_parity",
    "evaluate_model_pair",
    "evaluate_segmentation_parity",
    "extract_crop_replicate_numpy",
    "identify_classify_exclude_nodes",
    "identify_detect_exclude_nodes",
    "identify_segment_exclude_nodes",
    "inspect_avx2_u8s8_saturation_risk",
    "load_sample_entries",
    "main",
    "meets_parity_gate",
    "morph_open_cross3_numpy",
    "preprocess_sample_for_spec",
    "quantize_onnx_model",
    "resize_area_exact_numpy",
    "resolve_model_spec",
    "strip_unused_opset_imports",
]


def canonicalize_fp16_model_to_fp32(model: Any) -> Tuple[Any, bool]:
    """将带边界 FP16 Cast 包装与 FP16 权重的 ONNX 图无损规范化为标准 FP32 图，供静态 INT8 QDQ 使用。"""
    import numpy as np  # type: ignore[import-not-found]
    from onnx import TensorProto, numpy_helper  # type: ignore[import-not-found]

    has_fp16 = any(init.data_type == TensorProto.FLOAT16 for init in model.graph.initializer)
    if not has_fp16:
        for node in model.graph.node:
            if node.op_type == "Cast" and any(a.name == "to" and a.i == TensorProto.FLOAT16 for a in node.attribute):
                has_fp16 = True
                break
    if not has_fp16:
        return model, False

    new_inits = []
    for init in model.graph.initializer:
        if init.data_type == TensorProto.FLOAT16:
            arr = numpy_helper.to_array(init).astype(np.float32)
            new_inits.append(numpy_helper.from_array(arr, name=init.name))
        else:
            new_inits.append(init)
    del model.graph.initializer[:]
    model.graph.initializer.extend(new_inits)

    for node in model.graph.node:
        for attr in node.attribute:
            if attr.HasField("t") and attr.t.data_type == TensorProto.FLOAT16:
                arr = numpy_helper.to_array(attr.t).astype(np.float32)
                attr.t.CopyFrom(numpy_helper.from_array(arr, name=attr.t.name))

    graph_in_names = {i.name for i in model.graph.input}
    graph_out_names = {o.name for o in model.graph.output}
    remap_in: Dict[str, str] = {}
    remap_out: Dict[str, str] = {}
    kept_nodes = []

    for node in model.graph.node:
        if node.op_type == "Cast" and len(node.input) == 1 and len(node.output) == 1:
            to_attr = next((a for a in node.attribute if a.name == "to"), None)
            to_type = to_attr.i if to_attr is not None else -1
            if to_type == TensorProto.FLOAT16 and node.input[0] in graph_in_names:
                remap_in[node.output[0]] = node.input[0]
                continue
            if to_type == TensorProto.FLOAT and node.output[0] in graph_out_names:
                remap_out[node.input[0]] = node.output[0]
                continue
            if to_type == TensorProto.FLOAT16 and to_attr is not None:
                to_attr.i = TensorProto.FLOAT
        kept_nodes.append(node)

    for node in kept_nodes:
        for idx, name in enumerate(node.input):
            if name in remap_in:
                node.input[idx] = remap_in[name]
            elif name in remap_out:
                node.input[idx] = remap_out[name]
        for idx, name in enumerate(node.output):
            if name in remap_out:
                node.output[idx] = remap_out[name]

    del model.graph.node[:]
    model.graph.node.extend(kept_nodes)
    for vi in list(model.graph.input) + list(model.graph.output):
        if vi.type.HasField("tensor_type") and vi.type.tensor_type.elem_type == TensorProto.FLOAT16:
            vi.type.tensor_type.elem_type = TensorProto.FLOAT
    del model.graph.value_info[:]
    return model, True


def strip_unused_opset_imports(model: Any) -> List[str]:
    """剥离未被任何图/子图/函数节点引用的冗余 ``opset_import`` 域（如残留 ``ai.onnx.ml`` opset 5）。

    递归遍历控制流节点属性中的 ``GRAPH`` / ``GRAPHS`` 子图；返回被移除的域名列表，默认域始终保留。
    """
    from onnx import AttributeProto  # type: ignore[import-not-found]

    used_domains = {"", "ai.onnx"}

    def _collect_from_nodes(nodes: Any) -> None:
        for node in nodes:
            used_domains.add(node.domain or "")
            for attr in getattr(node, "attribute", ()):
                if attr.type == AttributeProto.GRAPH and attr.HasField("g"):
                    _collect_from_nodes(attr.g.node)
                elif attr.type == AttributeProto.GRAPHS:
                    for subg in attr.graphs:
                        _collect_from_nodes(subg.node)

    _collect_from_nodes(model.graph.node)
    for fn in getattr(model, "functions", ()):
        _collect_from_nodes(fn.node)

    kept = []
    removed: List[str] = []
    for imp in model.opset_import:
        dom = imp.domain or ""
        if dom in used_domains:
            kept.append(imp)
        else:
            removed.append(dom)
    if removed:
        del model.opset_import[:]
        model.opset_import.extend(kept)
    return removed


def _finalize_exported_model(src_model: Any, dst_path: Path, quant_scheme: str) -> List[str]:
    """回写源模型 ``metadata_props``、写入 ``petit.quant_scheme`` 并剥离冗余 opset 域。"""
    import onnx  # type: ignore[import-not-found]

    out_m = onnx.load(str(dst_path))
    prop_map = {p.key: p for p in out_m.metadata_props}
    changed = False
    for prop in src_model.metadata_props:
        if prop.key not in prop_map:
            entry = out_m.metadata_props.add()
            entry.key = prop.key
            entry.value = prop.value
            prop_map[prop.key] = entry
            changed = True
    # 供运行期 Auto EP 路由区分 XNNPACK 原生 s8s8/u8u8 与旧版 u8s8。
    if "petit.quant_scheme" in prop_map:
        if prop_map["petit.quant_scheme"].value != quant_scheme:
            prop_map["petit.quant_scheme"].value = quant_scheme
            changed = True
    else:
        entry = out_m.metadata_props.add()
        entry.key = "petit.quant_scheme"
        entry.value = quant_scheme
        changed = True
    removed_domains = strip_unused_opset_imports(out_m)
    if removed_domains:
        changed = True
    if changed:
        onnx.save(out_m, str(dst_path))
    return removed_domains


def check_dataset_hygiene(
    calib_entries: Sequence[Dict[str, Any]],
    eval_entries: Sequence[Dict[str, Any]],
    *,
    near_dup_mad_threshold: float = 5.0,
    compute_visual: bool = True,
) -> Dict[str, Any]:
    """检测校准集与验证集间的路径/内容重叠以及 64x36 RGB 缩略图最近邻 MAD 近重复。"""
    calib_paths = [Path(e["path"]) for e in calib_entries]
    eval_paths = [Path(e["path"]) for e in eval_entries]
    norm_calib = {os.path.normcase(str(p.resolve())) for p in calib_paths}
    exact_path_overlap = sum(1 for p in eval_paths if os.path.normcase(str(p.resolve())) in norm_calib)

    sha_cache: Dict[str, str] = {}

    def _get_sha(p: Path) -> str:
        key = os.path.normcase(str(p.resolve()))
        if key not in sha_cache:
            sha_cache[key] = qfd.sha256_file(p)
        return sha_cache[key]

    calib_shas = {_get_sha(p) for p in calib_paths if p.is_file()}
    exact_sha256_overlap = sum(1 for p in eval_paths if p.is_file() and _get_sha(p) in calib_shas)

    near_dup_count: Optional[int] = None
    min_mad: Optional[float] = None
    median_mad: Optional[float] = None
    if compute_visual and calib_paths and eval_paths:
        try:
            import numpy as np  # type: ignore[import-not-found]
            from PIL import Image  # type: ignore[import-not-found]
        except ImportError:
            np = None  # type: ignore[assignment]
            Image = None  # type: ignore[assignment]
        if np is not None and Image is not None:
            thumb_cache: Dict[str, Any] = {}

            def _load_thumb(p: Path) -> Any:
                key = os.path.normcase(str(p.resolve()))
                if key not in thumb_cache:
                    with Image.open(p) as im:
                        arr = np.asarray(im.convert("RGB").resize((64, 36), Image.Resampling.BILINEAR), dtype=np.float32)
                    thumb_cache[key] = arr.reshape(-1)
                return thumb_cache[key]

            c_mat = np.stack([_load_thumb(p) for p in calib_paths if p.is_file()], axis=0)
            if c_mat.shape[0] > 0:
                nn_mads: List[float] = []
                for p in eval_paths:
                    if not p.is_file():
                        continue
                    ev = _load_thumb(p)
                    mads = np.mean(np.abs(c_mat - ev[None, :]), axis=1)
                    nn_mads.append(float(np.min(mads)))
                if nn_mads:
                    near_dup_count = sum(1 for m in nn_mads if m < near_dup_mad_threshold)
                    min_mad = round(min(nn_mads), 4)
                    median_mad = round(float(statistics.median(nn_mads)), 4)

    return {
        "calib_count": len(calib_entries),
        "eval_count": len(eval_entries),
        "exact_path_overlap": exact_path_overlap,
        "exact_sha256_overlap": exact_sha256_overlap,
        "near_dup_mad_threshold": near_dup_mad_threshold,
        "near_dup_mad_lt_5_count": near_dup_count,
        "min_cross_split_mad": min_mad,
        "median_cross_split_mad": median_mad,
    }


def analyze_int8_weight_avx2_pair_risk(weight_arr: Any) -> Dict[str, Any]:
    """静态分析单个 INT8 权值张量在无 VNNI 的 x86_64 AVX2 (VPMADDUBSW) 下的 16-bit 饱和风险。

    在无 AVX-512/AVX-VNNI 的 x86_64 CPU（如 MuMu 模拟器）上，ORT MLAS 对 U8S8 成对执行
    ``p = a0 * w0 + a1 * w1``（``a0, a1 in [0, 255]``）并饱和截断到 ``int16 [-32768, 32767]``。
    仅当相邻同号权重满足 ``255 * (max(w0,0) + max(w1,0)) > 32767`` 或
    ``255 * (min(w0,0) + min(w1,0)) < -32768``（即同号和绝对值 >= 129）时才可能溢出；
    若开启 ``reduce_range=True``（权值约束在 ``[-64, 64]``），最大乘累加为 ``32640 <= 32767``，数学上零溢出。
    """
    import numpy as np  # type: ignore[import-not-found]

    arr = np.asarray(weight_arr, dtype=np.int32)
    if arr.size == 0:
        return {
            "max_abs_weight": 0,
            "exceeds_7bit": False,
            "total_pairs": 0,
            "risky_pairs": 0,
            "risky_pair_ratio": 0.0,
            "worst_pos_pair_sum": 0,
            "worst_neg_pair_sum": 0,
            "worst_same_sign_pair_abs_sum": 0,
        }

    max_abs = int(np.max(np.abs(arr)))
    if arr.ndim == 4:
        flat = arr.reshape(arr.shape[0], -1)
    elif arr.ndim == 2:
        flat = arr
    else:
        flat = arr.reshape(1, -1)

    if flat.shape[1] % 2 == 1:
        flat = np.pad(flat, ((0, 0), (0, 1)), mode="constant", constant_values=0)

    w0 = flat[:, 0::2]
    w1 = flat[:, 1::2]
    pos_sum = np.maximum(w0, 0) + np.maximum(w1, 0)
    neg_sum = np.minimum(w0, 0) + np.minimum(w1, 0)
    risky_mask = (pos_sum * 255 > 32767) | (neg_sum * 255 < -32768)

    total_pairs = int(risky_mask.size)
    risky_pairs = int(np.sum(risky_mask))
    worst_pos = int(np.max(pos_sum)) if total_pairs > 0 else 0
    worst_neg = int(np.min(neg_sum)) if total_pairs > 0 else 0
    worst_abs = max(worst_pos, -worst_neg)
    return {
        "max_abs_weight": max_abs,
        "exceeds_7bit": bool(max_abs > 64),
        "total_pairs": total_pairs,
        "risky_pairs": risky_pairs,
        "risky_pair_ratio": round(risky_pairs / max(1, total_pairs), 6),
        "worst_pos_pair_sum": worst_pos,
        "worst_neg_pair_sum": worst_neg,
        "worst_same_sign_pair_abs_sum": worst_abs,
    }


def build_avx2_saturation_warning(
    *,
    mode: str,
    reduce_range: bool,
    max_abs_weight: Optional[int] = None,
    risky_pairs: int = 0,
    total_pairs: int = 0,
    sampled_saturated_nodes: int = 0,
    peak_pair_accum_abs: int = 0,
) -> Optional[str]:
    """针对 ``qdq-u8s8`` 生成可操作的无 VNNI AVX2 16-bit 饱和风险告警文本。"""
    if mode != "qdq-u8s8":
        return None
    if reduce_range:
        if max_abs_weight is not None and max_abs_weight > 64:
            return (
                f"reduce_range=True 已开启，但导出权值仍检测到 max_abs_weight={max_abs_weight} > 64，"
                "存在无 VNNI x86_64 AVX2 VPMADDUBSW 16-bit 饱和风险，请检查 ORT 量化选项。"
            )
        return None
    if sampled_saturated_nodes > 0:
        return (
            f"检测到高危 AVX2 无 VNNI 16-bit 饱和风险 (mode=qdq-u8s8, reduce_range=False): "
            f"真实采样中 {sampled_saturated_nodes} 个量化算子的成对乘累加极值达 {peak_pair_accum_abs} (>32767)。"
            "在 MuMu 等无 AVX-512/AVX-VNNI 的 x86_64 AVX2 设备上可能触发 VPMADDUBSW 静默精度偏移；"
            "建议改用 --reduce-range (U8S7)、--mode qdq-s8s8，或在无 VNNI 环境下做真实 Eval 精度对账。"
        )
    if risky_pairs > 0:
        ratio_pct = 100.0 * risky_pairs / max(1, total_pairs)
        return (
            f"检测到潜在 AVX2 无 VNNI 16-bit 饱和风险 (mode=qdq-u8s8, reduce_range=False): "
            f"静态权值存在 {risky_pairs}/{total_pairs} ({ratio_pct:.2f}%) 组高危同号配对 (max_abs={max_abs_weight})。"
            "若目标覆盖 MuMu 等无 VNNI 的 x86_64 AVX2 设备，建议启用 --reduce-range (U8S7)、"
            "改用 --mode qdq-s8s8，或在无 VNNI 模拟器上完成真实 Eval 集端到端精度对账。"
        )
    if max_abs_weight is None:
        return (
            "计划以 mode=qdq-u8s8 且 reduce_range=False 量化：若目标包含无 VNNI 的 x86_64 AVX2 模拟器（如 MuMu），"
            "存在 VPMADDUBSW 16-bit 饱和偏移风险，建议按需开启 --reduce-range 或完成无 VNNI 真机/模拟器 Eval 对账。"
        )
    return None


def _run_avx2_sampled_activation_check(
    model: Any,
    u8s8_candidates: Sequence[Dict[str, Any]],
    sample_entries: Sequence[Dict[str, Any]],
    spec: ModelQuantSpec,
    *,
    max_sample_check: int = 4,
    max_probe_nodes: int = 16,
) -> Dict[str, Any]:
    """在少量真实样本上抓取高危 U8S8 算子的 UINT8 激活极值，估算实际成对乘累加是否突破 int16 范围。"""
    import copy
    import numpy as np  # type: ignore[import-not-found]
    import onnxruntime as ort  # type: ignore[import-not-found]
    from onnx import TensorProto, helper  # type: ignore[import-not-found]

    ranked = sorted(
        [c for c in u8s8_candidates if c["risky_pairs"] > 0 and c.get("act_q_tensor")],
        key=lambda x: (x["risky_pair_ratio"], x["risky_pairs"]),
        reverse=True,
    )[:max_probe_nodes]
    if not ranked or not sample_entries:
        return {
            "samples_checked": 0,
            "probed_nodes": 0,
            "saturated_nodes_max": 0,
            "saturated_nodes_p99": 0,
            "peak_pair_accum_abs": 0,
            "saturated_examples": [],
        }

    probe_model = copy.deepcopy(model)
    existing_outs = {o.name for o in probe_model.graph.output}
    probe_tensors: List[str] = []
    seen_probe: set[str] = set()
    for item in ranked:
        tname = item["act_q_tensor"]
        if tname in seen_probe:
            continue
        seen_probe.add(tname)
        probe_tensors.append(tname)
        if tname not in existing_outs:
            probe_model.graph.output.append(helper.make_tensor_value_info(tname, TensorProto.UINT8, None))

    so = ort.SessionOptions()
    so.intra_op_num_threads = 2
    so.inter_op_num_threads = 1
    so.graph_optimization_level = ort.GraphOptimizationLevel.ORT_DISABLE_ALL
    sess = ort.InferenceSession(probe_model.SerializeToString(), sess_options=so, providers=["CPUExecutionProvider"])
    in_name = sess.get_inputs()[0].name

    ch_max_by_tensor: Dict[str, Any] = {}
    ch_p99_by_tensor: Dict[str, Any] = {}
    samples_used = 0
    for entry in list(sample_entries)[: max(1, max_sample_check)]:
        tensor, _ = preprocess_sample_for_spec(entry, spec)
        outs = sess.run(probe_tensors, {in_name: tensor})
        samples_used += 1
        for tname, val in zip(probe_tensors, outs):
            arr = np.asarray(val, dtype=np.int32)
            if arr.ndim == 4:
                # NCHW -> 按输入通道 C 聚合真实采样最大值与 P99。
                cur_max = np.max(arr, axis=(0, 2, 3))
                cur_p99 = np.percentile(arr, 99.0, axis=(0, 2, 3))
            elif arr.ndim >= 2:
                axes = tuple(range(arr.ndim - 1))
                cur_max = np.max(arr, axis=axes)
                cur_p99 = np.percentile(arr, 99.0, axis=axes)
            else:
                cur_max = np.asarray([int(np.max(arr))], dtype=np.int32)
                cur_p99 = np.asarray([float(np.percentile(arr, 99.0))], dtype=np.float64)
            if tname not in ch_max_by_tensor:
                ch_max_by_tensor[tname] = cur_max.astype(np.int32)
                ch_p99_by_tensor[tname] = cur_p99.astype(np.float64)
            else:
                ch_max_by_tensor[tname] = np.maximum(ch_max_by_tensor[tname], cur_max.astype(np.int32))
                ch_p99_by_tensor[tname] = np.maximum(ch_p99_by_tensor[tname], cur_p99.astype(np.float64))

    saturated_nodes_max = 0
    saturated_nodes_p99 = 0
    peak_accum_abs = 0
    saturated_examples: List[Dict[str, Any]] = []

    def _peak_pair_for_ch_vec(w_arr: Any, act_vec: Any) -> int:
        """基于每输入通道真实激活上界计算 NCHW 与 NHWC 两种 MLAS 打包方式下的最坏成对乘累加绝对值。"""
        w = np.asarray(w_arr, dtype=np.int32)
        a = np.asarray(act_vec, dtype=np.float64).reshape(-1)
        best = 0
        if w.ndim == 4:
            _o, c_in, kh, kw = w.shape
            if a.size != c_in:
                a_exp = np.full((c_in,), float(np.max(a)) if a.size > 0 else 255.0, dtype=np.float64)
            else:
                a_exp = a
            # 1) NCHW 展平配对：通道 c 重复 kh*kw 次
            w_nchw = w.reshape(w.shape[0], -1)
            a_nchw = np.repeat(a_exp, kh * kw)
            # 2) NHWC 展平配对（MLAS NCHWc/NHWC 真实打包顺序）：相邻输入通道 (2k, 2k+1) 配对
            w_nhwc = np.transpose(w, (0, 2, 3, 1)).reshape(w.shape[0], -1)
            a_nhwc = np.tile(a_exp, kh * kw)
            layouts = ((w_nchw, a_nchw), (w_nhwc, a_nhwc))
        elif w.ndim == 2:
            k_dim = w.shape[1]
            a_vec = a if a.size == k_dim else np.full((k_dim,), float(np.max(a)) if a.size > 0 else 255.0, dtype=np.float64)
            layouts = ((w, a_vec),)
        else:
            return 0

        for w_mat, a_line in layouts:
            if w_mat.shape[1] % 2 == 1:
                w_mat = np.pad(w_mat, ((0, 0), (0, 1)), mode="constant", constant_values=0)
                a_line = np.pad(a_line, (0, 1), mode="constant", constant_values=0.0)
            w0, w1 = w_mat[:, 0::2], w_mat[:, 1::2]
            a0, a1 = a_line[0::2][None, :], a_line[1::2][None, :]
            pos_peak = float(np.max(a0 * np.maximum(w0, 0) + a1 * np.maximum(w1, 0)))
            neg_peak = float(np.min(a0 * np.minimum(w0, 0) + a1 * np.minimum(w1, 0)))
            best = max(best, int(round(max(pos_peak, -neg_peak))))
        return best

    for item in ranked:
        tname = item["act_q_tensor"]
        if tname not in ch_max_by_tensor:
            continue
        peak_max = _peak_pair_for_ch_vec(item["weight_arr"], ch_max_by_tensor[tname])
        peak_p99 = _peak_pair_for_ch_vec(item["weight_arr"], ch_p99_by_tensor[tname])
        peak_accum_abs = max(peak_accum_abs, peak_max)
        if peak_max > 32767:
            saturated_nodes_max += 1
            if len(saturated_examples) < 5:
                saturated_examples.append(
                    {
                        "node": item["node"],
                        "weight": item["weight_name"],
                        "peak_pair_max": peak_max,
                        "peak_pair_p99": peak_p99,
                    }
                )
        if peak_p99 > 32767:
            saturated_nodes_p99 += 1

    return {
        "samples_checked": samples_used,
        "probed_nodes": len(ranked),
        "saturated_nodes_max": saturated_nodes_max,
        "saturated_nodes_p99": saturated_nodes_p99,
        "peak_pair_accum_abs": peak_accum_abs,
        "saturated_examples": saturated_examples,
    }


def inspect_avx2_u8s8_saturation_risk(
    model_or_path: Any,
    *,
    mode: str = "qdq-u8s8",
    reduce_range: bool = False,
    sample_entries: Optional[Sequence[Dict[str, Any]]] = None,
    spec: Optional[ModelQuantSpec] = None,
    max_sample_check: int = 4,
) -> Dict[str, Any]:
    """对量化后 ONNX 模型执行无 VNNI AVX2 (VPMADDUBSW) 16-bit 饱和静态 + 可选采样风险检查。"""
    if mode != "qdq-u8s8":
        return {
            "applicable": False,
            "mode": mode,
            "reduce_range": bool(reduce_range),
            "risk_level": "none",
            "avx2_overflow_possible": False,
            "warnings": [],
        }

    import onnx  # type: ignore[import-not-found]
    from onnx import TensorProto, numpy_helper  # type: ignore[import-not-found]

    model = onnx.load(str(model_or_path)) if isinstance(model_or_path, (str, Path)) else model_or_path
    init_map = {init.name: init for init in model.graph.initializer}
    dq_by_out = {n.output[0]: n for n in model.graph.node if n.op_type == "DequantizeLinear" and n.output}

    # 先收集与 Conv/MatMul/Gemm 关联的 INT8 权值与对应 UINT8 激活张量，再兜底覆盖其余 INT8 权值。
    inspected_names: set[str] = set()
    tensor_summaries: List[Dict[str, Any]] = []
    u8s8_candidates: List[Dict[str, Any]] = []
    u8s8_node_count = 0

    for node in model.graph.node:
        if node.op_type not in ("Conv", "MatMul", "Gemm") or len(node.input) < 2:
            continue
        w_in = node.input[1]
        w_dq = dq_by_out.get(w_in)
        w_init_name = w_dq.input[0] if (w_dq is not None and w_dq.input) else w_in
        w_init = init_map.get(w_init_name)
        if w_init is None or w_init.data_type != TensorProto.INT8:
            continue

        a_dq = dq_by_out.get(node.input[0])
        act_q_tensor = ""
        act_zp: Optional[int] = None
        if a_dq is not None and a_dq.input:
            act_q_tensor = a_dq.input[0]
            if len(a_dq.input) >= 3 and a_dq.input[2] in init_map:
                zp_init = init_map[a_dq.input[2]]
                if zp_init.data_type == TensorProto.UINT8:
                    u8s8_node_count += 1
                    zp_arr = numpy_helper.to_array(zp_init).reshape(-1)
                    if zp_arr.size > 0:
                        act_zp = int(zp_arr[0])

        w_arr = numpy_helper.to_array(w_init)
        stats = analyze_int8_weight_avx2_pair_risk(w_arr)
        if w_init_name not in inspected_names:
            inspected_names.add(w_init_name)
            tensor_summaries.append({"name": w_init_name, "node": node.name or node.op_type, **stats})
        if act_q_tensor:
            u8s8_candidates.append(
                {
                    "node": node.name or node.op_type,
                    "weight_name": w_init_name,
                    "weight_arr": w_arr,
                    "act_q_tensor": act_q_tensor,
                    "act_zp": act_zp,
                    **stats,
                }
            )

    for init in model.graph.initializer:
        if init.data_type != TensorProto.INT8 or init.name in inspected_names:
            continue
        arr = numpy_helper.to_array(init)
        if arr.size < 2:
            continue
        inspected_names.add(init.name)
        stats = analyze_int8_weight_avx2_pair_risk(arr)
        tensor_summaries.append({"name": init.name, "node": "", **stats})

    total_pairs = sum(s["total_pairs"] for s in tensor_summaries)
    risky_pairs = sum(s["risky_pairs"] for s in tensor_summaries)
    max_abs_weight = max((s["max_abs_weight"] for s in tensor_summaries), default=0)
    worst_pair_sum = max((s["worst_same_sign_pair_abs_sum"] for s in tensor_summaries), default=0)
    tensors_exceeding_7bit = sum(1 for s in tensor_summaries if s["exceeds_7bit"])
    risky_ratio = round(risky_pairs / max(1, total_pairs), 6)
    top_risky = sorted(
        [
            {
                "name": s["name"],
                "node": s["node"],
                "max_abs_weight": s["max_abs_weight"],
                "risky_pairs": s["risky_pairs"],
                "total_pairs": s["total_pairs"],
                "risky_pair_ratio": s["risky_pair_ratio"],
            }
            for s in tensor_summaries
            if s["risky_pairs"] > 0
        ],
        key=lambda x: (x["risky_pair_ratio"], x["risky_pairs"]),
        reverse=True,
    )[:5]

    sampling_res: Optional[Dict[str, Any]] = None
    if not reduce_range and risky_pairs > 0 and sample_entries and spec is not None and u8s8_candidates:
        sampling_res = _run_avx2_sampled_activation_check(
            model,
            u8s8_candidates,
            sample_entries,
            spec,
            max_sample_check=max_sample_check,
        )

    sampled_sat_nodes = int(sampling_res["saturated_nodes_max"]) if sampling_res is not None else 0
    peak_pair_abs = int(sampling_res["peak_pair_accum_abs"]) if sampling_res is not None else 0

    overflow_possible = bool(risky_pairs > 0 or max_abs_weight > 64)
    if reduce_range:
        risk_level = "high" if max_abs_weight > 64 else "none"
    elif not overflow_possible:
        risk_level = "none"
    elif sampled_sat_nodes > 0 or risky_ratio >= 0.05:
        risk_level = "high"
    else:
        risk_level = "medium"

    warning_msg = build_avx2_saturation_warning(
        mode=mode,
        reduce_range=reduce_range,
        max_abs_weight=max_abs_weight,
        risky_pairs=risky_pairs,
        total_pairs=total_pairs,
        sampled_saturated_nodes=sampled_sat_nodes,
        peak_pair_accum_abs=peak_pair_abs,
    )
    out: Dict[str, Any] = {
        "applicable": True,
        "mode": mode,
        "reduce_range": bool(reduce_range),
        "risk_level": risk_level,
        "avx2_overflow_possible": overflow_possible,
        "inspected_weight_tensors": len(tensor_summaries),
        "u8s8_node_count": u8s8_node_count,
        "max_abs_weight": max_abs_weight,
        "tensors_exceeding_7bit": tensors_exceeding_7bit,
        "total_pairs": total_pairs,
        "risky_pairs": risky_pairs,
        "risky_pair_ratio": risky_ratio,
        "worst_same_sign_pair_abs_sum": worst_pair_sum,
        "top_risky_tensors": top_risky,
        "warnings": [warning_msg] if warning_msg else [],
    }
    if sampling_res is not None:
        out["sampling"] = sampling_res
    return out


def _build_unified_calib_reader(input_name: str, entries: Sequence[Dict[str, Any]], spec: ModelQuantSpec) -> Any:
    return build_sequence_calib_reader(
        input_name,
        entries,
        lambda entry: preprocess_sample_for_spec(entry, spec)[0],
    )


def quantize_onnx_model(
    input_model: Path,
    output_model: Path,
    spec: ModelQuantSpec,
    *,
    calib_entries: Sequence[Dict[str, Any]],
    mode: str = "qdq-u8s8",
    exclude_preset: Optional[str] = None,
    extra_exclude: Sequence[str] = (),
    op_types_preset: str = "all",
    calibration_method: str = "minmax",
    per_channel: bool = True,
    reduce_range: bool = False,
    target_opset: int = qfd.DEFAULT_TARGET_OPSET,
    preprocess_graph: bool = True,
    percentile: float = 99.99,
) -> Dict[str, Any]:
    """统一执行三模型族静态 INT8 QDQ 量化（自动处理 FP16 去包装、opset 升级与 metadata 保留）。"""
    import onnx  # type: ignore[import-not-found]
    from onnx import version_converter  # type: ignore[import-not-found]
    from onnxruntime.quantization import (  # type: ignore[import-not-found]
        CalibrationMethod,
        QuantFormat,
        QuantType,
        quant_pre_process,
        quantize_static,
    )

    if not input_model.is_file():
        raise FileNotFoundError(f"input model not found: {input_model}")
    if not calib_entries:
        raise ValueError("static QDQ quantization requires at least one calibration sample")
    if mode not in ("qdq-u8s8", "qdq-s8s8"):
        raise ValueError(f"unsupported mode '{mode}', expected qdq-u8s8 or qdq-s8s8")

    eff_exclude = exclude_preset or spec.default_exclude
    output_model.parent.mkdir(parents=True, exist_ok=True)

    with tempfile.TemporaryDirectory(prefix=".tmp_onnx_quant_", dir=str(output_model.parent)) as td:
        tmp_dir = Path(td)
        orig_model = onnx.load(str(input_model))
        orig_opset = max((o.version for o in orig_model.opset_import if o.domain in ("", "ai.onnx")), default=12)

        work_model, was_fp16 = canonicalize_fp16_model_to_fp32(onnx.load(str(input_model)))
        eff_opset = max(orig_opset, target_opset)
        if eff_opset > orig_opset:
            work_model = version_converter.convert_version(work_model, eff_opset)
        work_in = tmp_dir / "work_fp32.onnx"
        onnx.save(work_model, str(work_in))

        prep_path = tmp_dir / "preprocessed.onnx"
        if preprocess_graph:
            # 全部 7 个模型均为静态形状，跳过 sympy 符号推理降低依赖并避免复杂 Resize/Shape 误改。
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
        specs, out_names, in_names = qfd.extract_node_specs_from_onnx(prep_model)
        if spec.family == "detect":
            excl_info = identify_detect_exclude_nodes(
                specs, out_names, in_names, preset=eff_exclude, extra_exclude=extra_exclude
            )
        elif spec.family == "segment":
            excl_info = identify_segment_exclude_nodes(
                specs, out_names, in_names, preset=eff_exclude, extra_exclude=extra_exclude
            )
        elif spec.family == "classify":
            excl_info = identify_classify_exclude_nodes(
                specs, out_names, in_names, preset=eff_exclude, extra_exclude=extra_exclude
            )
        else:
            raise ValueError(f"unsupported family: {spec.family}")

        exclude_nodes = excl_info["exclude_nodes"]
        op_types = qfd.OP_TYPE_PRESETS[op_types_preset]
        input_name = in_names[0] if in_names else "images"

        calib_map = {
            "minmax": CalibrationMethod.MinMax,
            "entropy": CalibrationMethod.Entropy,
            "percentile": CalibrationMethod.Percentile,
        }
        act_type = QuantType.QUInt8 if mode == "qdq-u8s8" else QuantType.QInt8
        extra_options: Dict[str, Any] = {
            "WeightSymmetric": True,
            "ActivationSymmetric": (mode == "qdq-s8s8"),
            "AddQDQPairToWeight": False,
        }
        if calibration_method == "percentile":
            extra_options["CalibPercentile"] = float(percentile)

        tmp_out = tmp_dir / "quantized.onnx"
        reader = _build_unified_calib_reader(input_name, calib_entries, spec)
        quantize_static(
            model_input=str(quant_src),
            model_output=str(tmp_out),
            calibration_data_reader=reader,
            quant_format=QuantFormat.QDQ,
            op_types_to_quantize=op_types,
            per_channel=per_channel,
            reduce_range=reduce_range,
            activation_type=act_type,
            weight_type=QuantType.QInt8,
            nodes_to_exclude=exclude_nodes,
            calibrate_method=calib_map[calibration_method],
            extra_options=extra_options,
        )
        quant_scheme = "s8s8" if mode == "qdq-s8s8" else "u8s8"
        removed_domains = _finalize_exported_model(orig_model, tmp_out, quant_scheme)
        onnx.checker.check_model(str(tmp_out))
        os.replace(str(tmp_out), str(output_model))

    return {
        "model_id": spec.model_id,
        "family": spec.family,
        "mode": mode,
        "quant_scheme": quant_scheme,
        "reduce_range": bool(reduce_range),
        "weight_range": [-64, 64] if reduce_range else [-127, 127],
        "removed_opset_domains": removed_domains,
        "source_was_fp16": was_fp16,
        "orig_opset": orig_opset,
        "target_opset": eff_opset,
        "has_builtin_sub_div": excl_info.get("has_builtin_sub_div", False),
        "exclude_preset": eff_exclude,
        "op_types_preset": op_types_preset,
        "calibration_method": calibration_method,
        "per_channel": per_channel,
        "excluded_node_count": len(exclude_nodes),
        "excluded_nodes": exclude_nodes,
        "calib_count": len(calib_entries),
    }


def evaluate_model_pair(
    ref_model: Path,
    cand_model: Path,
    spec: ModelQuantSpec,
    eval_entries: Sequence[Dict[str, Any]],
    *,
    threads: int = 2,
    ep_mode: str = "cpu",
    conf_override: Optional[float] = None,
    gold_conf_override: Optional[float] = None,
    nms_iou: float = 0.45,
    match_iou: float = 0.50,
) -> Dict[str, Any]:
    """在独立验证样本上对比原版模型与量化模型的精度一致性。"""
    import numpy as np  # type: ignore[import-not-found]

    if not eval_entries:
        raise ValueError("eval_entries must not be empty")
    ref_sess, _, _ = qfd.create_ort_session(ref_model, threads=threads, ep_mode=ep_mode)
    cand_sess, _, _ = qfd.create_ort_session(cand_model, threads=threads, ep_mode=ep_mode)
    r_in, r_out = ref_sess.get_inputs()[0].name, ref_sess.get_outputs()[0].name
    c_in, c_out = cand_sess.get_inputs()[0].name, cand_sess.get_outputs()[0].name

    if spec.family == "detect":
        conf = conf_override if conf_override is not None else spec.default_conf
        gold_conf = gold_conf_override if gold_conf_override is not None else spec.gold_conf
        ref_frames: List[List[qfd.FishDetBox]] = []
        cand_frames: List[List[qfd.FishDetBox]] = []
        scales_720: List[float] = []
        for entry in eval_entries:
            tensor, meta = preprocess_sample_for_spec(entry, spec)
            lb = meta["letterbox"]
            r_raw = ref_sess.run([r_out], {r_in: tensor})[0]
            c_raw = cand_sess.run([c_out], {c_in: tensor})[0]
            ref_frames.append(
                decode_yolo_output(r_raw, lb, num_classes=spec.num_classes, conf_default=conf, gold_conf=gold_conf, nms_iou=nms_iou)
            )
            cand_frames.append(
                decode_yolo_output(c_raw, lb, num_classes=spec.num_classes, conf_default=conf, gold_conf=gold_conf, nms_iou=nms_iou)
            )
            scales_720.append(720.0 / float(max(1, lb.src_h)))
        summary = qfd.evaluate_detection_parity(
            ref_frames, cand_frames, match_iou=match_iou, frame_scales_to_720=scales_720
        )
        ref_cls_cnt: Dict[str, int] = {}
        cand_cls_cnt: Dict[str, int] = {}
        for boxes in ref_frames:
            for b in boxes:
                ref_cls_cnt[str(b.class_id)] = ref_cls_cnt.get(str(b.class_id), 0) + 1
        for boxes in cand_frames:
            for b in boxes:
                cand_cls_cnt[str(b.class_id)] = cand_cls_cnt.get(str(b.class_id), 0) + 1
        summary["ref_per_class_boxes"] = ref_cls_cnt
        summary["cand_per_class_boxes"] = cand_cls_cnt
        return summary

    if spec.family == "segment":
        ref_prod_masks: List[List[int]] = []
        cand_prod_masks: List[List[int]] = []
        ref_argmax_masks: List[List[int]] = []
        cand_argmax_masks: List[List[int]] = []
        frame_names: List[str] = []
        logits_maes: List[float] = []
        for entry in eval_entries:
            tensor, _meta = preprocess_sample_for_spec(entry, spec)
            r_raw = ref_sess.run([r_out], {r_in: tensor})[0]
            c_raw = cand_sess.run([c_out], {c_in: tensor})[0]
            logits_maes.append(float(np.mean(np.abs(r_raw - c_raw))))
            r_prod, r_det = decode_segment_logits_numpy(r_raw, spec)
            c_prod, c_det = decode_segment_logits_numpy(c_raw, spec)
            ref_prod_masks.append(r_prod.reshape(-1).tolist())
            cand_prod_masks.append(c_prod.reshape(-1).tolist())
            ref_argmax_masks.append(r_det["argmax_mask"].reshape(-1).tolist())
            cand_argmax_masks.append(c_det["argmax_mask"].reshape(-1).tolist())
            frame_names.append(Path(entry["path"]).name)

        prod_res = evaluate_segmentation_parity(
            ref_prod_masks, cand_prod_masks, num_classes=spec.num_classes, class_names=spec.class_names, frame_names=frame_names
        )
        argmax_res = evaluate_segmentation_parity(
            ref_argmax_masks, cand_argmax_masks, num_classes=spec.num_classes, class_names=spec.class_names, frame_names=frame_names
        )
        prod_res["argmax_miou_present_classes"] = argmax_res["miou_present_classes"]
        prod_res["argmax_per_class_iou"] = argmax_res["per_class_iou"]
        prod_res["argmax_pixel_agreement"] = argmax_res["pixel_agreement"]
        prod_res["logits_mae"] = round(statistics.fmean(logits_maes), 6)
        return prod_res

    if spec.family == "classify":
        ref_logits: List[List[float]] = []
        cand_logits: List[List[float]] = []
        for entry in eval_entries:
            tensor, _meta = preprocess_sample_for_spec(entry, spec)
            r_raw = ref_sess.run([r_out], {r_in: tensor})[0].reshape(-1)
            c_raw = cand_sess.run([c_out], {c_in: tensor})[0].reshape(-1)
            ref_logits.append([float(v) for v in r_raw.tolist()])
            cand_logits.append([float(v) for v in c_raw.tolist()])
        return evaluate_classification_parity(ref_logits, cand_logits, class_names=spec.class_names)

    raise ValueError(f"unsupported family: {spec.family}")


def build_arg_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(
        prog="quantize_onnx_models.py",
        description="统一全模型静态 INT8 QDQ 量化与精度/速度/体积验收 CLI（检测/分割/分类三族）。",
    )
    p.add_argument("--input", type=Path, required=True, help="输入源 ONNX 模型路径")
    p.add_argument("-o", "--output", type=Path, default=None, help="量化产物路径（缺省按 <stem>_int8.onnx 生成）")
    p.add_argument("--model-id", type=str, default=None, help=f"预置模型 ID（{', '.join(MODEL_SPECS)}）")
    p.add_argument("--family", choices=("detect", "segment", "classify"), default=None, help="模型族（未知 model-id 时必填）")
    p.add_argument("--mode", choices=("qdq-u8s8", "qdq-s8s8"), default="qdq-u8s8", help="量化格式（默认 qdq-u8s8）")
    p.add_argument(
        "--quant-scheme",
        choices=("s8s8", "u8s8"),
        default=None,
        help="量化方案快捷开关（s8s8 启用 QInt8xQInt8 per-channel 供 XNNPACK+KleidiAI 加速并写入 metadata petit.quant_scheme）",
    )
    p.add_argument("--calib-dir", type=Path, default=None, help="校准图像目录")
    p.add_argument("--calib-list", type=Path, default=None, help="校准图像路径清单文件")
    p.add_argument("--calib-manifest", type=Path, default=None, help="带裁窗坐标的校准 JSON 清单")
    p.add_argument("--max-calib", type=int, default=96, help="最大校准样本数（默认 96）")
    p.add_argument("--eval-dir", type=Path, default=None, help="独立验证图像目录")
    p.add_argument("--eval-list", type=Path, default=None, help="独立验证图像路径清单文件")
    p.add_argument("--eval-manifest", type=Path, default=None, help="带裁窗坐标的验证 JSON 清单")
    p.add_argument("--max-eval", type=int, default=0, help="最大验证样本数（0 表示全量）")
    p.add_argument("--exclude-preset", type=str, default=None, help="覆盖默认敏感层排除预设")
    p.add_argument("--extra-exclude-nodes", type=str, default="", help="逗号分隔的额外排除节点名")
    p.add_argument("--op-types", choices=tuple(qfd.OP_TYPE_PRESETS.keys()), default="all", help="参与量化的算子集预设")
    p.add_argument("--calibration-method", choices=("minmax", "entropy", "percentile"), default="minmax", help="静态校准法")
    p.add_argument("--percentile", type=float, default=99.99, help="percentile 校准百分位")
    p.add_argument("--no-per-channel", action="store_true", help="关闭权值逐通道量化")
    p.add_argument(
        "--reduce-range",
        action="store_true",
        help="启用 7-bit 权值降范围（U8S7，权值 [-64, 64]），彻底规避无 VNNI 的 x86_64 AVX2 VPMADDUBSW 16-bit 饱和溢出",
    )
    p.add_argument("--no-preprocess", action="store_true", help="跳过 ORT quant_pre_process")
    p.add_argument("--opset", type=int, default=qfd.DEFAULT_TARGET_OPSET, help="QDQ 目标 opset（默认 13）")
    p.add_argument("--ep", choices=("auto", "cpu", "xnnpack"), default="cpu", help="ORT EP（默认 cpu，对齐移动端 MLAS）")
    p.add_argument("--threads", type=str, default="1,2", help="速度基准线程列表（默认 1,2）")
    p.add_argument("--warmup-runs", type=int, default=6, help="测速预热轮数")
    p.add_argument("--benchmark-runs", type=int, default=30, help="测速计时轮数（0 跳过测速）")
    p.add_argument("--conf", type=float, default=None, help="覆盖检测模型置信度阈值")
    p.add_argument("--gold-conf", type=float, default=None, help="覆盖 fish_det 金鱼置信度阈值")
    p.add_argument("--nms-iou", type=float, default=0.45, help="检测 NMS IoU 阈值")
    p.add_argument("--match-iou", type=float, default=0.50, help="检测匹配 IoU 阈值")
    p.add_argument("--seed", type=int, default=42, help="确定性抽样随机种子")
    p.add_argument("--auto-tune", action="store_true", help="精度未达门禁时按敏感层梯度自动收紧并择优落盘")
    p.add_argument("--strict-gate", action="store_true", help="验证集未通过精度门禁时返回非零退出码")
    p.add_argument("--report-json", type=Path, default=None, help="输出完整 JSON 报告路径")
    p.add_argument("--dry-run", action="store_true", help="仅校验参数、规格、依赖与抽样数量，不执行量化")
    return p


def main(argv: Optional[Sequence[str]] = None) -> int:
    parser = build_arg_parser()
    args = parser.parse_args(argv)

    try:
        spec = resolve_model_spec(args.model_id, args.input, args.family)
        threads_list = qfd._parse_threads_csv(args.threads)
        calib_entries = load_sample_entries(
            args.calib_dir,
            list_file=args.calib_list,
            crop_manifest=args.calib_manifest,
            max_count=args.max_calib if args.max_calib > 0 else None,
            seed=args.seed,
        )
        eval_entries = load_sample_entries(
            args.eval_dir,
            list_file=args.eval_list,
            crop_manifest=args.eval_manifest,
            max_count=args.max_eval if args.max_eval > 0 else None,
            seed=args.seed + 1,
        )
    except (ValueError, FileNotFoundError) as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 2 if isinstance(exc, ValueError) else 1

    output_path = args.output or args.input.with_name(default_int8_filename(args.input))
    eff_mode = f"qdq-{args.quant_scheme}" if args.quant_scheme is not None else args.mode
    eff_quant_scheme = "s8s8" if eff_mode == "qdq-s8s8" else "u8s8"
    extra_excl = [s.strip() for s in args.extra_exclude_nodes.split(",") if s.strip()]
    deps = qfd.check_runtime_dependencies()
    dataset_hygiene: Optional[Dict[str, Any]] = (
        check_dataset_hygiene(calib_entries, eval_entries, compute_visual=not args.dry_run)
        if (calib_entries and eval_entries)
        else None
    )

    if args.dry_run:
        plan: Dict[str, Any] = {
            "dry_run": True,
            "model_id": spec.model_id,
            "family": spec.family,
            "input_shape": [1, 3, spec.input_h, spec.input_w],
            "num_classes": spec.num_classes,
            "input_exists": args.input.is_file(),
            "output_name": output_path.name,
            "mode": eff_mode,
            "quant_scheme": eff_quant_scheme,
            "exclude_preset": args.exclude_preset or spec.default_exclude,
            "op_types_preset": args.op_types,
            "calibration_method": args.calibration_method,
            "per_channel": not args.no_per_channel,
            "reduce_range": bool(args.reduce_range),
            "threads": threads_list,
            "calib_selected_count": len(calib_entries),
            "eval_selected_count": len(eval_entries),
            "dependencies": deps,
        }
        advisory = build_avx2_saturation_warning(mode=eff_mode, reduce_range=bool(args.reduce_range))
        if advisory is not None:
            plan["avx2_saturation_advisory"] = advisory
        if dataset_hygiene is not None:
            plan["dataset_hygiene"] = dataset_hygiene
        if args.input.is_file():
            raw_b, zip_b = qfd.measure_zip_deflate_size(args.input)
            plan["input_size"] = {"raw_bytes": raw_b, "zip_bytes": zip_b}
        out_txt = json.dumps(plan, indent=2, ensure_ascii=False)
        if args.report_json is not None:
            qfd._atomic_write_text_lf(args.report_json, out_txt + "\n")
        print(out_txt)
        return 0

    if not args.input.is_file():
        print(f"error: input model not found: {args.input}", file=sys.stderr)
        return 1
    if (
        args.strict_gate
        and dataset_hygiene is not None
        and (dataset_hygiene["exact_path_overlap"] > 0 or dataset_hygiene["exact_sha256_overlap"] > 0)
    ):
        print(
            f"error: cross-split dataset leakage detected for {spec.model_id} "
            f"(exact_path_overlap={dataset_hygiene['exact_path_overlap']}, "
            f"exact_sha256_overlap={dataset_hygiene['exact_sha256_overlap']})",
            file=sys.stderr,
        )
        return 4
    missing = [k for k, ok in deps.items() if not ok]
    if missing:
        print(f"error: missing required packages: {', '.join(missing)}", file=sys.stderr)
        return 2

    output_path.parent.mkdir(parents=True, exist_ok=True)
    tune_history: List[Dict[str, Any]] = []
    parity_res: Optional[Dict[str, Any]] = None
    if args.auto_tune and eval_entries:
        candidates = list(AUTO_TUNE_CANDIDATES[spec.family])
        best_score = -1e9
        best_q_meta: Optional[Dict[str, Any]] = None
        best_parity: Optional[Dict[str, Any]] = None
        with tempfile.TemporaryDirectory(prefix=".tmp_autotune_", dir=str(output_path.parent)) as td:
            best_path = Path(td) / "best.onnx"
            for idx, (cand_excl, cand_ops, cand_cal) in enumerate(candidates):
                cand_path = Path(td) / f"cand_{idx}.onnx"
                cand_meta = quantize_onnx_model(
                    args.input,
                    cand_path,
                    spec,
                    calib_entries=calib_entries,
                    mode=eff_mode,
                    exclude_preset=cand_excl,
                    extra_exclude=extra_excl,
                    op_types_preset=cand_ops,
                    calibration_method=cand_cal,
                    per_channel=not args.no_per_channel,
                    reduce_range=bool(args.reduce_range),
                    target_opset=args.opset,
                    preprocess_graph=not args.no_preprocess,
                    percentile=args.percentile,
                )
                cand_parity = evaluate_model_pair(
                    args.input,
                    cand_path,
                    spec,
                    eval_entries,
                    threads=max(threads_list),
                    ep_mode=args.ep,
                    conf_override=args.conf,
                    gold_conf_override=args.gold_conf,
                    nms_iou=args.nms_iou,
                    match_iou=args.match_iou,
                )
                passed, score = meets_parity_gate(spec.family, cand_parity)
                tune_history.append(
                    {"exclude_preset": cand_excl, "op_types": cand_ops, "calib": cand_cal, "passed": passed, "score": score}
                )
                if score > best_score:
                    best_score = score
                    best_q_meta = cand_meta
                    best_parity = cand_parity
                    os.replace(str(cand_path), str(best_path))
                if passed:
                    break
            os.replace(str(best_path), str(output_path))
        assert best_q_meta is not None
        q_meta = best_q_meta
        parity_res = best_parity
    else:
        q_meta = quantize_onnx_model(
            args.input,
            output_path,
            spec,
            calib_entries=calib_entries,
            mode=eff_mode,
            exclude_preset=args.exclude_preset,
            extra_exclude=extra_excl,
            op_types_preset=args.op_types,
            calibration_method=args.calibration_method,
            per_channel=not args.no_per_channel,
            reduce_range=bool(args.reduce_range),
            target_opset=args.opset,
            preprocess_graph=not args.no_preprocess,
            percentile=args.percentile,
        )

    ref_raw, ref_zip = qfd.measure_zip_deflate_size(args.input)
    out_raw, out_zip = qfd.measure_zip_deflate_size(output_path)
    opt_ops = qfd.inspect_optimized_graph_ops(output_path, threads=threads_list[0], ep_mode=args.ep)
    avx2_sat = inspect_avx2_u8s8_saturation_risk(
        output_path,
        mode=eff_mode,
        reduce_range=bool(args.reduce_range),
        sample_entries=(eval_entries or calib_entries),
        spec=spec,
    )
    for warn_msg in avx2_sat.get("warnings", ()):
        print(f"WARNING: {warn_msg}", file=sys.stderr)
    result: Dict[str, Any] = {
        "model_id": spec.model_id,
        "family": spec.family,
        "input_model": args.input.name,
        "output_model": output_path.name,
        "output_sha256": qfd.sha256_file(output_path),
        "quantization": q_meta,
        "avx2_saturation_risk": avx2_sat,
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
        "optimized_ops": opt_ops,
        "qlinear_conv_fused": opt_ops.get("QLinearConv", 0) > 0,
    }
    if tune_history:
        result["auto_tune_history"] = tune_history
    if dataset_hygiene is not None:
        result["dataset_hygiene"] = dataset_hygiene

    if args.benchmark_runs > 0:
        sample_entry = eval_entries[0] if eval_entries else calib_entries[0]
        sample_tensor, _ = preprocess_sample_for_spec(sample_entry, spec)
        ref_lat = qfd.benchmark_model_latency(
            args.input, sample_tensor, threads_list=threads_list, warmup_runs=args.warmup_runs, benchmark_runs=args.benchmark_runs, ep_mode=args.ep
        )
        cand_lat = qfd.benchmark_model_latency(
            output_path, sample_tensor, threads_list=threads_list, warmup_runs=args.warmup_runs, benchmark_runs=args.benchmark_runs, ep_mode=args.ep
        )
        speedup = {
            th: round(ref_lat[th]["p50_ms"] / cand_lat[th]["p50_ms"], 3) if cand_lat[th]["p50_ms"] > 0 else None
            for th in ref_lat
        }
        result["latency"] = {"ref": ref_lat, "quant": cand_lat, "p50_speedup": speedup}

    if eval_entries:
        result["parity"] = parity_res if parity_res is not None else evaluate_model_pair(
            args.input,
            output_path,
            spec,
            eval_entries,
            threads=max(threads_list),
            ep_mode=args.ep,
            conf_override=args.conf,
            gold_conf_override=args.gold_conf,
            nms_iou=args.nms_iou,
            match_iou=args.match_iou,
        )
        gate_passed, gate_score = meets_parity_gate(spec.family, result["parity"])
        result["parity_gate_passed"] = gate_passed
        result["parity_gate_score"] = gate_score

    out_txt = json.dumps(result, indent=2, ensure_ascii=False)
    if args.report_json is not None:
        qfd._atomic_write_text_lf(args.report_json, out_txt + "\n")
    print(out_txt)
    if args.strict_gate and eval_entries and not result.get("parity_gate_passed", False):
        print(
            f"error: parity gate failed for {spec.model_id} (score={result.get('parity_gate_score')})",
            file=sys.stderr,
        )
        return 3
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
