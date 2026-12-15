#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""将 PaddleOCR ONNX 模型权重转换为 FP16-B（存储期 FP16、加载期常量折叠回 FP32）。

核心原理（FP16-B / fp16_weights）：
  - 仅将满足安全门禁的高维 FP32 权重 initializer（默认 ndim >= 2 且 numel >= 64、全有限、
    max(|x|) <= 65000）编码为 IEEE 754 FLOAT16，并改名为 `<name>__fp16`；
  - 在 GraphProto.node 头部插入标准 ONNX `Cast(input=<name>__fp16, output=<name>, to=FLOAT)`；
  - 模型输入/输出张量类型、1D bias/BN/LayerNorm/标量常量、全部计算算子均保持纯 FP32；
  - ONNX Runtime（含 MaaFramework/FastDeploy PP-OCR）在会话加载期经 ConstantFolding 将
    `Cast(FLOAT16 -> FLOAT)` 一次性折叠为 FP32 常量，无运行期 Cast 开销且规避 INT8 生僻字掉点。

用法：
    python scripts/convert_ocr_fp16.py --verify --update-manifest
    python scripts/convert_ocr_fp16.py --input a.onnx --output b.onnx --verify
"""
from __future__ import annotations

import argparse
import hashlib
import json
import math
import os
import re
import struct
import sys
import tempfile
import uuid
import zipfile
from dataclasses import dataclass
from pathlib import Path
from typing import Any, Iterable, Sequence

# ONNX TensorProto.DataType 枚举常量（参见 onnx.proto3）
TENSOR_FLOAT = 1
TENSOR_FLOAT16 = 10

# ONNX AttributeProto.AttributeType.INT
ATTR_INT = 2

# 支持 Cast(FLOAT16 -> FLOAT) 常量折叠的最低标准 ONNX opset 版本
MIN_ONNX_OPSET = 9

# FastDeploy PP-OCR / ORT 兼容验证过的默认核心算子集合（遇未知/自定义域算子时可拦截）
SAFE_PPOCR_OPS: frozenset[str] = frozenset({
    "Add",
    "AveragePool",
    "BatchNormalization",
    "Cast",
    "Clip",
    "Concat",
    "Constant",
    "Conv",
    "ConvTranspose",
    "Div",
    "Erf",
    "Exp",
    "Flatten",
    "Gather",
    "Gemm",
    "GlobalAveragePool",
    "HardSigmoid",
    "HardSwish",
    "Identity",
    "LayerNormalization",
    "LeakyRelu",
    "MatMul",
    "MaxPool",
    "Mul",
    "Pad",
    "Pow",
    "ReduceMean",
    "Relu",
    "Reshape",
    "Resize",
    "Shape",
    "Sigmoid",
    "Slice",
    "Softmax",
    "Split",
    "Sqrt",
    "Squeeze",
    "Sub",
    "Tanh",
    "Transpose",
    "Unsqueeze",
})

FP16_SUFFIX = "__fp16"
CAST_NODE_PREFIX = "fp16b_cast_"

REPO_ROOT = Path(__file__).resolve().parent.parent
DEFAULT_OCR_DIR = REPO_ROOT / "resource" / "resource" / "model" / "ocr"
DEFAULT_MANIFEST = REPO_ROOT / "resource" / "manifest.json"
DEFAULT_TPL_DIR = REPO_ROOT / "resource" / "resource" / "image"


class OcrFp16ConversionError(RuntimeError):
    """ONNX FP16-B 转换或安全/精度门禁失败异常。"""


@dataclass(frozen=True)
class ConversionStats:
    converted_initializers: int
    skipped_initializers: int
    already_fp16_initializers: int
    fp32_bytes_converted: int
    input_bytes: int
    output_bytes: int
    opset_version: int
    op_types: tuple[str, ...]
    skipped_reasons: dict[str, int]


def _encode_varint(val: int) -> bytes:
    if val < 0:
        val &= (1 << 64) - 1
    out = bytearray()
    while True:
        b = val & 0x7F
        val >>= 7
        if val:
            out.append(b | 0x80)
        else:
            out.append(b)
            break
    return bytes(out)


def _encode_field(field_no: int, wire_type: int, payload: bytes) -> bytes:
    tag = _encode_varint((field_no << 3) | wire_type)
    if wire_type == 2:
        return tag + _encode_varint(len(payload)) + payload
    return tag + payload


def _read_varint(buf: bytes, pos: int) -> tuple[int, int]:
    val = 0
    shift = 0
    end = len(buf)
    while True:
        if pos >= end:
            raise OcrFp16ConversionError("ONNX protobuf varint 截断损坏")
        b = buf[pos]
        pos += 1
        val |= (b & 0x7F) << shift
        if not (b & 0x80):
            return val, pos
        shift += 7
        if shift > 70:
            raise OcrFp16ConversionError("ONNX protobuf varint 长度非法")


def _iter_raw_fields(buf: bytes) -> Iterable[tuple[int, int, Any, bytes]]:
    pos = 0
    end = len(buf)
    while pos < end:
        start = pos
        tag, pos = _read_varint(buf, pos)
        field_no = tag >> 3
        wire_type = tag & 7
        if wire_type == 0:
            val, pos = _read_varint(buf, pos)
            yield field_no, wire_type, val, buf[start:pos]
        elif wire_type == 1:
            if pos + 8 > end:
                raise OcrFp16ConversionError("ONNX protobuf fixed64 截断")
            val = buf[pos : pos + 8]
            pos += 8
            yield field_no, wire_type, val, buf[start:pos]
        elif wire_type == 2:
            length, pos = _read_varint(buf, pos)
            if pos + length > end:
                raise OcrFp16ConversionError("ONNX protobuf length-delimited 字段截断")
            val = buf[pos : pos + length]
            pos += length
            yield field_no, wire_type, val, buf[start:pos]
        elif wire_type == 5:
            if pos + 4 > end:
                raise OcrFp16ConversionError("ONNX protobuf fixed32 截断")
            val = buf[pos : pos + 4]
            pos += 4
            yield field_no, wire_type, val, buf[start:pos]
        else:
            raise OcrFp16ConversionError(f"不支持的 ONNX protobuf wire_type={wire_type}")


def _build_cast_node(src_name: str, dst_name: str, node_name: str, to_dtype: int = TENSOR_FLOAT) -> bytes:
    """构造标准 ONNX `Cast(src -> dst, to=FLOAT)` NodeProto 字节流。"""
    attr = (
        _encode_field(1, 2, b"to")
        + _encode_field(3, 0, _encode_varint(to_dtype))
        + _encode_field(20, 0, _encode_varint(ATTR_INT))
    )
    return (
        _encode_field(1, 2, src_name.encode("utf-8"))
        + _encode_field(2, 2, dst_name.encode("utf-8"))
        + _encode_field(3, 2, node_name.encode("utf-8"))
        + _encode_field(4, 2, b"Cast")
        + _encode_field(5, 2, attr)
    )


def _float32_to_float16_bytes(raw_f32: bytes, float_list: Sequence[float]) -> tuple[bytes | None, int, str]:
    """将 FP32 张量载荷安全转换为 IEEE 754 FP16 字节流；遇非有限值或接近溢出则拒绝转换。"""
    try:
        import numpy as np  # type: ignore[import-not-found]
    except ImportError:
        np = None

    if np is not None:
        arr = (
            np.frombuffer(raw_f32, dtype="<f4")
            if raw_f32
            else np.asarray(float_list, dtype="<f4")
        )
        numel = int(arr.size)
        if numel == 0:
            return None, 0, "empty"
        if not bool(np.all(np.isfinite(arr))):
            return None, numel, "non_finite"
        max_abs = float(np.max(np.abs(arr)))
        return arr, numel, f"ok:{max_abs}"

    vals = (
        struct.unpack(f"<{len(raw_f32) // 4}f", raw_f32)
        if raw_f32
        else tuple(float_list)
    )
    numel = len(vals)
    if numel == 0:
        return None, 0, "empty"
    max_abs = 0.0
    for v in vals:
        if not math.isfinite(v):
            return None, numel, "non_finite"
        av = abs(v)
        if av > max_abs:
            max_abs = av
    return vals, numel, f"ok:{max_abs}"


def _pack_fp16_payload(values: Any) -> bytes:
    try:
        import numpy as np  # type: ignore[import-not-found]

        if isinstance(values, np.ndarray):
            return values.astype("<f2").tobytes()
    except ImportError:
        pass
    return b"".join(struct.pack("<e", float(v)) for v in values)


def _try_convert_initializer(
    tensor_buf: bytes,
    *,
    protected_names: set[str],
    existing_names: set[str],
    min_ndim: int,
    min_numel: int,
    max_abs: float,
    exclude_regexes: Sequence[re.Pattern[str]],
) -> tuple[str, str, bytes, int] | tuple[None, str, None, int]:
    """检查单个 TensorProto 是否可安全降为 FP16；返回 (orig, fp16_name, new_buf, fp32_bytes) 或 (None, reason, None, 0)。"""
    dims: list[int] = []
    dtype = 0
    name = ""
    raw_data = b""
    float_data: list[float] = []
    other_raw: list[bytes] = []

    for fn, wt, val, raw in _iter_raw_fields(tensor_buf):
        if fn == 1:
            if wt == 0:
                dims.append(int(val))
            elif wt == 2:
                pos = 0
                while pos < len(val):
                    d, pos = _read_varint(val, pos)
                    dims.append(int(d))
        elif fn == 2:
            dtype = int(val)
        elif fn == 4:
            if wt == 5:
                float_data.append(struct.unpack("<f", val)[0])
            elif wt == 2:
                float_data.extend(struct.unpack(f"<{len(val) // 4}f", val))
        elif fn == 8:
            name = val.decode("utf-8")
        elif fn == 9:
            raw_data = val
        elif fn == 13:
            # external_data 张量不直接就地重写
            return None, "external_data", None, 0
        else:
            other_raw.append(raw)

    if dtype == TENSOR_FLOAT16:
        return None, "already_fp16", None, 0
    if dtype != TENSOR_FLOAT:
        return None, "non_fp32", None, 0
    if not name or name.endswith(FP16_SUFFIX):
        return None, "invalid_or_fp16_name", None, 0
    if name in protected_names:
        return None, "graph_io_name", None, 0
    if any(rx.search(name) for rx in exclude_regexes):
        return None, "excluded_pattern", None, 0
    if len(dims) < min_ndim:
        return None, "low_ndim", None, 0
    if raw_data and (len(raw_data) % 4 != 0):
        raise OcrFp16ConversionError(f"Tensor '{name}' raw_data 长度非 4 的倍数：{len(raw_data)}")

    values, numel, status = _float32_to_float16_bytes(raw_data, float_data)
    if values is None:
        return None, status, None, 0
    if numel < min_numel:
        return None, "small_numel", None, 0
    actual_max = float(status.split(":", 1)[1])
    if actual_max > max_abs:
        return None, "overflow_risk", None, 0

    fp16_name = f"{name}{FP16_SUFFIX}"
    if fp16_name in existing_names:
        return None, "name_collision", None, 0

    fp16_bytes = _pack_fp16_payload(values)
    rebuilt = bytearray()
    for d in dims:
        rebuilt.extend(_encode_field(1, 0, _encode_varint(d)))
    rebuilt.extend(_encode_field(2, 0, _encode_varint(TENSOR_FLOAT16)))
    rebuilt.extend(_encode_field(8, 2, fp16_name.encode("utf-8")))
    rebuilt.extend(_encode_field(9, 2, fp16_bytes))
    for raw in other_raw:
        rebuilt.extend(raw)
    return name, fp16_name, bytes(rebuilt), numel * 4


def convert_onnx_bytes_fp16b(
    src_bytes: bytes,
    *,
    min_ndim: int = 2,
    min_numel: int = 64,
    max_abs: float = 65000.0,
    exclude_patterns: Sequence[str] = (),
    enforce_op_whitelist: bool = True,
    allowed_ops: frozenset[str] = SAFE_PPOCR_OPS,
) -> tuple[bytes, ConversionStats]:
    """将 ONNX 模型字节流转换为 FP16-B 字节流，返回 `(dst_bytes, stats)`。"""
    if not src_bytes:
        raise OcrFp16ConversionError("输入 ONNX 模型为空")

    exclude_regexes = [re.compile(pat) for pat in exclude_patterns]

    # 第一遍：检查 opset 与定位 GraphProto
    opset_version = 0
    graph_count = 0
    for fn, wt, val, _raw in _iter_raw_fields(src_bytes):
        if fn == 8 and wt == 2:
            domain = ""
            ver = 0
            for f2, _w2, v2, _r2 in _iter_raw_fields(val):
                if f2 == 1:
                    domain = v2.decode("utf-8")
                elif f2 == 2:
                    ver = int(v2)
            if domain in ("", "ai.onnx"):
                opset_version = max(opset_version, ver)
        elif fn == 7 and wt == 2:
            graph_count += 1

    if graph_count != 1:
        raise OcrFp16ConversionError(f"ONNX 模型 GraphProto 数量异常（期望 1，实测 {graph_count}）")
    if opset_version < MIN_ONNX_OPSET:
        raise OcrFp16ConversionError(
            f"ONNX 默认 opset 版本过低（{opset_version} < {MIN_ONNX_OPSET}），不满足安全 Cast(FP16->FP32) 门禁"
        )

    out_model = bytearray()
    converted = 0
    skipped = 0
    already_fp16 = 0
    fp32_bytes_converted = 0
    skipped_reasons: dict[str, int] = {}
    op_types: set[str] = set()

    for fn, wt, val, raw in _iter_raw_fields(src_bytes):
        if fn != 7:
            out_model.extend(raw)
            continue

        # 预扫图内 IO 名称、既有节点名与算子集合
        protected_names: set[str] = set()
        existing_names: set[str] = set()
        existing_node_names: set[str] = set()
        disallowed_ops: set[str] = set()
        for gfn, gwt, gv, _graw in _iter_raw_fields(val):
            if gfn == 1 and gwt == 2:
                op_type = ""
                domain = ""
                for f2, _w2, v2, _r2 in _iter_raw_fields(gv):
                    if f2 in (1, 2):
                        existing_names.add(v2.decode("utf-8"))
                    elif f2 == 3:
                        existing_node_names.add(v2.decode("utf-8"))
                    elif f2 == 4:
                        op_type = v2.decode("utf-8")
                    elif f2 == 7:
                        domain = v2.decode("utf-8")
                if op_type:
                    op_types.add(op_type)
                    if enforce_op_whitelist and (domain not in ("", "ai.onnx") or op_type not in allowed_ops):
                        disallowed_ops.add(f"{domain}:{op_type}" if domain else op_type)
            elif gfn == 5 and gwt == 2:
                for f2, _w2, v2, _r2 in _iter_raw_fields(gv):
                    if f2 == 8:
                        existing_names.add(v2.decode("utf-8"))
            elif gfn in (11, 12) and gwt == 2:
                for f2, _w2, v2, _r2 in _iter_raw_fields(gv):
                    if f2 == 1:
                        nm = v2.decode("utf-8")
                        protected_names.add(nm)
                        existing_names.add(nm)

        if disallowed_ops:
            raise OcrFp16ConversionError(
                f"检测到未在 FastDeploy/ORT PP-OCR 白名单中的算子，已阻断转换：{sorted(disallowed_ops)}"
            )

        cast_nodes: list[bytes] = []
        existing_nodes: list[bytes] = []
        new_inits: list[bytes] = []
        other_fields: list[bytes] = []

        cast_seq = 0
        for gfn, gwt, gv, graw in _iter_raw_fields(val):
            if gfn == 1:
                existing_nodes.append(graw)
            elif gfn == 5:
                orig_name, fp16_or_reason, rebuilt_t, nbytes = _try_convert_initializer(
                    gv,
                    protected_names=protected_names,
                    existing_names=existing_names,
                    min_ndim=min_ndim,
                    min_numel=min_numel,
                    max_abs=max_abs,
                    exclude_regexes=exclude_regexes,
                )
                if orig_name is not None and rebuilt_t is not None:
                    while f"{CAST_NODE_PREFIX}{cast_seq}" in existing_node_names:
                        cast_seq += 1
                    node_name = f"{CAST_NODE_PREFIX}{cast_seq}"
                    existing_node_names.add(node_name)
                    existing_names.add(fp16_or_reason)
                    cast_seq += 1
                    new_inits.append(_encode_field(5, 2, rebuilt_t))
                    cast_nodes.append(
                        _encode_field(1, 2, _build_cast_node(fp16_or_reason, orig_name, node_name))
                    )
                    converted += 1
                    fp32_bytes_converted += nbytes
                else:
                    new_inits.append(graw)
                    skipped += 1
                    if fp16_or_reason == "already_fp16":
                        already_fp16 += 1
                    skipped_reasons[fp16_or_reason] = skipped_reasons.get(fp16_or_reason, 0) + 1
            else:
                other_fields.append(graw)

        # 若无可转换权重（例如已转换过的模型），原样返回保持幂等
        if converted == 0:
            stats = ConversionStats(
                converted_initializers=0,
                skipped_initializers=skipped,
                already_fp16_initializers=already_fp16,
                fp32_bytes_converted=0,
                input_bytes=len(src_bytes),
                output_bytes=len(src_bytes),
                opset_version=opset_version,
                op_types=tuple(sorted(op_types)),
                skipped_reasons=skipped_reasons,
            )
            return src_bytes, stats

        graph_out = bytearray()
        for cn in cast_nodes:
            graph_out.extend(cn)
        for en in existing_nodes:
            graph_out.extend(en)
        for ini in new_inits:
            graph_out.extend(ini)
        for of in other_fields:
            graph_out.extend(of)
        out_model.extend(_encode_field(7, 2, bytes(graph_out)))

    dst_bytes = bytes(out_model)
    stats = ConversionStats(
        converted_initializers=converted,
        skipped_initializers=skipped,
        already_fp16_initializers=already_fp16,
        fp32_bytes_converted=fp32_bytes_converted,
        input_bytes=len(src_bytes),
        output_bytes=len(dst_bytes),
        opset_version=opset_version,
        op_types=tuple(sorted(op_types)),
        skipped_reasons=skipped_reasons,
    )
    return dst_bytes, stats


def compute_sha256(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def zip_deflate_size(data: bytes, level: int = 6) -> int:
    with tempfile.NamedTemporaryFile(suffix=".zip", delete=False) as tf:
        zp = Path(tf.name)
    try:
        with zipfile.ZipFile(zp, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=level) as zf:
            zf.writestr("model.onnx", data)
        return zp.stat().st_size
    finally:
        zp.unlink(missing_ok=True)


def verify_with_onnxruntime(
    fp32_path: Path,
    fp16_path: Path,
    *,
    role: str,
    keys_path: Path | None = None,
    template_dir: Path | None = None,
    det_min_iou: float = 0.99,
    rec_min_exact_ratio: float = 1.0,
) -> dict[str, Any]:
    """使用 onnxruntime 验证三档优化级别加载与 FP32 vs FP16-B 推理一致性。"""
    import numpy as np  # type: ignore[import-not-found]
    import onnxruntime as ort  # type: ignore[import-not-found]

    for opt_lvl in (
        ort.GraphOptimizationLevel.ORT_DISABLE_ALL,
        ort.GraphOptimizationLevel.ORT_ENABLE_BASIC,
        ort.GraphOptimizationLevel.ORT_ENABLE_ALL,
    ):
        so = ort.SessionOptions()
        so.graph_optimization_level = opt_lvl
        ort.InferenceSession(str(fp16_path), sess_options=so, providers=["CPUExecutionProvider"])

    s0 = ort.InferenceSession(str(fp32_path), providers=["CPUExecutionProvider"])
    s1 = ort.InferenceSession(str(fp16_path), providers=["CPUExecutionProvider"])
    in_name = s0.get_inputs()[0].name
    if s1.get_inputs()[0].type != "tensor(float)" or s1.get_outputs()[0].type != "tensor(float)":
        raise OcrFp16ConversionError(
            f"{fp16_path.name} IO 类型漂移：in={s1.get_inputs()[0].type}, out={s1.get_outputs()[0].type}"
        )

    samples: list[tuple[str, Any]] = []
    try:
        from PIL import Image, ImageDraw, ImageFont  # type: ignore[import-not-found]
    except ImportError:
        Image = None  # type: ignore[assignment]

    if Image is not None and template_dir and template_dir.is_dir():
        for rel in (
            "exploration/cook_reward_title.png",
            "exploration/cook_hq_title.png",
            "exploration/pickup_text.png",
            "exploration/cook_start_btn.png",
            "exploration/cook_hq_confirm.png",
            "exploration/cook_hq_cancel.png",
        ):
            p = template_dir / rel
            if p.is_file():
                samples.append((p.name, Image.open(p).convert("RGB")))

    if role == "det":
        mean = np.array([0.485, 0.456, 0.406], dtype=np.float32).reshape(3, 1, 1)
        std = np.array([0.229, 0.224, 0.225], dtype=np.float32).reshape(3, 1, 1)
        if not samples:
            rng = np.random.default_rng(42)
            x = rng.standard_normal((1, 3, 128, 128), dtype=np.float32)
            y0 = s0.run(None, {in_name: x})[0]
            y1 = s1.run(None, {in_name: x})[0]
            if not (np.all(np.isfinite(y0)) and np.all(np.isfinite(y1))):
                raise OcrFp16ConversionError("det.onnx FP16-B 随机输入校验出现 NaN/Inf")
            max_diff = float(np.max(np.abs(y0 - y1)))
            m0 = y0 > 0.3
            m1 = y1 > 0.3
            union = int(np.sum(m0 | m1))
            synth_iou = float(np.sum(m0 & m1) / union) if union > 0 else 1.0
            if synth_iou < det_min_iou or max_diff > 5e-2:
                raise OcrFp16ConversionError(
                    f"det.onnx FP16-B 随机输入门禁失败：iou={synth_iou:.6f}, max_diff={max_diff:.6f}"
                )
            return {"role": "det", "samples": 1, "max_abs_diff": max_diff, "min_iou": synth_iou}

        ious: list[float] = []
        max_diffs: list[float] = []
        mean_diffs: list[float] = []
        for _name, im in samples:
            w = max(64, ((im.width + 31) // 32) * 32)
            h = max(64, ((im.height + 31) // 32) * 32)
            canvas = Image.new("RGB", (w, h), (30, 30, 30))
            canvas.paste(im, (0, 0))
            x = np.array(canvas, dtype=np.float32).transpose(2, 0, 1) / 255.0
            x = ((x - mean) / std)[None, ...]
            y0 = s0.run(None, {in_name: x})[0]
            y1 = s1.run(None, {in_name: x})[0]
            max_diffs.append(float(np.max(np.abs(y0 - y1))))
            mean_diffs.append(float(np.mean(np.abs(y0 - y1))))
            m0 = y0 > 0.3
            m1 = y1 > 0.3
            union = int(np.sum(m0 | m1))
            ious.append(float(np.sum(m0 & m1) / union) if union > 0 else 1.0)
        min_iou = min(ious)
        if min_iou < det_min_iou:
            raise OcrFp16ConversionError(
                f"det.onnx FP16-B mask IoU 低于门禁：{min_iou:.6f} < {det_min_iou}"
            )
        return {
            "role": "det",
            "samples": len(samples),
            "min_iou": min_iou,
            "max_abs_diff": max(max_diffs),
            "mean_abs_diff": float(np.mean(mean_diffs)),
        }

    # rec 校验（真实模板 + 渲染中英文字条）
    keys: list[str] = [""]
    if keys_path and keys_path.is_file():
        keys.extend(keys_path.read_text(encoding="utf-8").splitlines())
    keys.append(" ")

    def _ctc(probs: Any) -> tuple[str, float]:
        idxs = probs[0].argmax(axis=-1)
        confs = probs[0].max(axis=-1)
        chars: list[str] = []
        scores: list[float] = []
        prev = -1
        for i, c in zip(idxs, confs):
            ii = int(i)
            if ii != 0 and ii != prev:
                chars.append(keys[ii] if ii < len(keys) else f"<{ii}>")
                scores.append(float(c))
            prev = ii
        return "".join(chars), (float(np.mean(scores)) if scores else 0.0)

    if Image is not None:
        font_path = next(
            (p for p in (r"C:\Windows\Fonts\msyh.ttc", r"C:\Windows\Fonts\simhei.ttf", "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf") if os.path.exists(p)),
            None,
        )
        if font_path:
            font = ImageFont.truetype(font_path, 28)
            for txt in (
                "星布谷地钓鱼自动辅助12345",
                "获得海鲜料理x99 体力不足",
                "Lv.45 海岸赶海 贝壳/海胆",
                "确认取消 继续对话 设置",
                "PetitMeow v0.3.7-beta.2",
            ):
                img = Image.new("RGB", (480, 48), (245, 240, 230))
                draw = ImageDraw.Draw(img)
                draw.text((10, 8), txt, fill=(35, 30, 25), font=font)
                samples.append((f"synth:{txt}", img))

    if not samples:
        rng = np.random.default_rng(42)
        x = rng.standard_normal((1, 3, 48, 160), dtype=np.float32)
        y0 = s0.run(None, {in_name: x})[0]
        y1 = s1.run(None, {in_name: x})[0]
        if not (np.all(np.isfinite(y0)) and np.all(np.isfinite(y1))):
            raise OcrFp16ConversionError("rec.onnx FP16-B 随机输入校验出现 NaN/Inf")
        t0, c0 = _ctc(y0)
        t1, c1 = _ctc(y1)
        max_logit_diff = float(np.max(np.abs(y0 - y1)))
        if t0 != t1 or max_logit_diff > 5e-2:
            raise OcrFp16ConversionError(
                f"rec.onnx FP16-B 随机输入门禁失败：ctc_match={t0 == t1}, max_logit_diff={max_logit_diff:.6f}"
            )
        return {
            "role": "rec",
            "samples": 1,
            "exact_matches": 1,
            "max_conf_diff": abs(c0 - c1),
            "max_logit_diff": max_logit_diff,
        }

    exact = 0
    max_conf_diff = 0.0
    max_logit_diff = 0.0
    details: list[dict[str, Any]] = []
    for label, im in samples:
        ratio = 48.0 / max(1, im.height)
        nw = max(48, int(round(im.width * ratio)))
        im_r = im.resize((nw, 48), Image.Resampling.BILINEAR)
        x = (np.array(im_r, dtype=np.float32).transpose(2, 0, 1) / 255.0 - 0.5) / 0.5
        x = x[None, ...]
        y0 = s0.run(None, {in_name: x})[0]
        y1 = s1.run(None, {in_name: x})[0]
        t0, c0 = _ctc(y0)
        t1, c1 = _ctc(y1)
        cd = abs(c0 - c1)
        ld = float(np.max(np.abs(y0 - y1)))
        max_conf_diff = max(max_conf_diff, cd)
        max_logit_diff = max(max_logit_diff, ld)
        ok = t0 == t1
        if ok:
            exact += 1
        details.append({"label": label, "match": ok, "fp32": t0, "fp16": t1, "conf_diff": cd})

    ratio_ok = exact / len(samples)
    if ratio_ok < rec_min_exact_ratio:
        mismatches = [d for d in details if not d["match"]]
        raise OcrFp16ConversionError(
            f"rec.onnx FP16-B 逐字一致率低于门禁：{exact}/{len(samples)} ({ratio_ok:.2%})；差异项={mismatches}"
        )
    return {
        "role": "rec",
        "samples": len(samples),
        "exact_matches": exact,
        "exact_ratio": ratio_ok,
        "max_conf_diff": max_conf_diff,
        "max_logit_diff": max_logit_diff,
        "details": details,
    }


def _atomic_write_bytes(path: Path, data: bytes) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_name(f"{path.name}.{os.getpid()}.{uuid.uuid4().hex[:8]}.tmp")
    try:
        tmp.write_bytes(data)
        tmp.replace(path)
    except BaseException:
        tmp.unlink(missing_ok=True)
        raise


def update_manifest_model_entries(
    manifest_path: Path,
    updates: dict[str, tuple[int, str]],
) -> int:
    """按相对路径更新 manifest.json 中模型的 size 与 sha256，严禁改动 version 字段。"""
    data = json.loads(manifest_path.read_text(encoding="utf-8"))
    orig_version = data.get("version")
    updated = 0
    for entry in data.get("models", []):
        rel = entry.get("path")
        if rel in updates:
            size, sha = updates[rel]
            entry["size"] = size
            entry["sha256"] = sha
            updated += 1
    assert data.get("version") == orig_version, "严禁修改 manifest.json 版本号"
    encoded = (json.dumps(data, ensure_ascii=False, indent=2) + "\n").encode("utf-8")
    _atomic_write_bytes(manifest_path, encoded)
    return updated


def convert_file(
    input_path: Path,
    output_path: Path,
    *,
    role: str,
    verify: bool,
    keys_path: Path | None,
    template_dir: Path | None,
    min_ndim: int = 2,
    min_numel: int = 64,
    max_abs: float = 65000.0,
    dry_run: bool = False,
) -> tuple[ConversionStats, dict[str, Any] | None]:
    src_bytes = input_path.read_bytes()
    dst_bytes, stats = convert_onnx_bytes_fp16b(
        src_bytes,
        min_ndim=min_ndim,
        min_numel=min_numel,
        max_abs=max_abs,
    )
    verify_report: dict[str, Any] | None = None
    if verify:
        with tempfile.TemporaryDirectory() as td:
            cand_path = Path(td) / output_path.name
            cand_path.write_bytes(dst_bytes)
            verify_report = verify_with_onnxruntime(
                input_path,
                cand_path,
                role=role,
                keys_path=keys_path,
                template_dir=template_dir,
            )
    if not dry_run and stats.converted_initializers > 0:
        _atomic_write_bytes(output_path, dst_bytes)
    return stats, verify_report


def build_arg_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description="将 PaddleOCR det.onnx / rec.onnx 转换为加载期折回 FP32 的 FP16-B 格式并验证精度"
    )
    parser.add_argument("--ocr-dir", type=Path, default=DEFAULT_OCR_DIR, help="OCR 模型目录（含 det.onnx/rec.onnx/keys.txt）")
    parser.add_argument("--input", type=Path, help="单文件输入 ONNX 路径（指定时忽略 --ocr-dir 批处理）")
    parser.add_argument("--output", type=Path, help="单文件输出 ONNX 路径（默认原地覆写 --input）")
    parser.add_argument("--role", choices=("det", "rec"), default="det", help="单文件模式校验角色")
    parser.add_argument("--verify", action="store_true", help="用 onnxruntime 执行三档优化加载与 FP32 vs FP16-B 精度校验")
    parser.add_argument("--dry-run", action="store_true", help="仅转换并校验，不落盘写入")
    parser.add_argument("--update-manifest", action="store_true", help="同步更新 resource/manifest.json 的 size 与 sha256")
    parser.add_argument("--manifest", type=Path, default=DEFAULT_MANIFEST, help="manifest.json 路径")
    parser.add_argument("--template-dir", type=Path, default=DEFAULT_TPL_DIR, help="用于 OCR 精度比对的游戏模板目录")
    parser.add_argument("--min-ndim", type=int, default=2, help="转换权重最低维度（默认 2，保持 1D bias/BN 为 FP32）")
    parser.add_argument("--min-numel", type=int, default=64, help="转换权重最低元素数（默认 64）")
    parser.add_argument("--max-abs", type=float, default=65000.0, help="允许转换为 FP16 的最大绝对值上限（默认 65000）")
    return parser


def main(argv: Sequence[str] | None = None) -> int:
    if sys.platform == "win32":
        if hasattr(sys.stdout, "reconfigure"):
            sys.stdout.reconfigure(encoding="utf-8", errors="replace")
        if hasattr(sys.stderr, "reconfigure"):
            sys.stderr.reconfigure(encoding="utf-8", errors="replace")

    args = build_arg_parser().parse_args(argv)
    targets: list[tuple[str, Path, Path, str]] = []
    if args.input:
        out_p = args.output or args.input
        targets.append((args.role, args.input, out_p, f"resource/model/ocr/{out_p.name}"))
    else:
        for role, name in (("det", "det.onnx"), ("rec", "rec.onnx")):
            p = args.ocr_dir / name
            targets.append((role, p, p, f"resource/model/ocr/{name}"))

    keys_path = (args.input.parent if args.input else args.ocr_dir) / "keys.txt"
    manifest_updates: dict[str, tuple[int, str]] = {}

    for role, src_p, dst_p, manifest_rel in targets:
        if not src_p.is_file():
            raise OcrFp16ConversionError(f"缺少输入 ONNX 文件：{src_p}")
        orig_zip = zip_deflate_size(src_p.read_bytes())
        stats, vrep = convert_file(
            src_p,
            dst_p,
            role=role,
            verify=args.verify,
            keys_path=keys_path,
            template_dir=args.template_dir,
            min_ndim=args.min_ndim,
            min_numel=args.min_numel,
            max_abs=args.max_abs,
            dry_run=args.dry_run,
        )
        final_bytes = dst_p.read_bytes() if (not args.dry_run and dst_p.is_file()) else None
        new_zip = zip_deflate_size(final_bytes) if final_bytes is not None else orig_zip
        saved_raw = stats.input_bytes - stats.output_bytes
        print(
            f"[OK] {src_p.name} ({role}): converted={stats.converted_initializers}, skipped={stats.skipped_initializers}, "
            f"already_fp16={stats.already_fp16_initializers} | "
            f"raw {stats.input_bytes:,} -> {stats.output_bytes:,} B (saved {saved_raw:,} B = {saved_raw / 1048576:.2f} MiB) | "
            f"zip6 {orig_zip:,} -> {new_zip:,} B (saved {orig_zip - new_zip:,} B = {(orig_zip - new_zip) / 1048576:.2f} MiB)"
        )
        if vrep is not None:
            summary = {k: v for k, v in vrep.items() if k != "details"}
            print(f"     verify: {json.dumps(summary, ensure_ascii=False)}")
            for d in vrep.get("details", []):
                print(
                    f"       - {d['label']}: match={d['match']} conf_diff={d['conf_diff']:.6f} "
                    f"text='{d['fp16']}'"
                )
        if final_bytes is not None:
            manifest_updates[manifest_rel] = (len(final_bytes), compute_sha256(final_bytes))

    if args.update_manifest and not args.dry_run and manifest_updates:
        count = update_manifest_model_entries(args.manifest, manifest_updates)
        print(f"[OK] 已更新 {args.manifest} 中 {count} 条 OCR 模型哈希与大小（version 保持不变）")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
