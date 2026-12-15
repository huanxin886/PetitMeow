#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""scripts/convert_ocr_fp16.py 的离线单元测试（零第三方依赖即可运行，有 onnxruntime 时自动追加端到端验证）。"""
from __future__ import annotations

import json
import struct
import sys
import tempfile
import unittest
from pathlib import Path

SCRIPTS_DIR = Path(__file__).resolve().parent
if str(SCRIPTS_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPTS_DIR))

import convert_ocr_fp16 as mod  # noqa: E402


def _make_tensor_proto(name: str, dims: list[int], values: list[float], dtype: int = mod.TENSOR_FLOAT) -> bytes:
    out = bytearray()
    for d in dims:
        out.extend(mod._encode_field(1, 0, mod._encode_varint(d)))
    out.extend(mod._encode_field(2, 0, mod._encode_varint(dtype)))
    out.extend(mod._encode_field(8, 2, name.encode("utf-8")))
    if dtype == mod.TENSOR_FLOAT:
        raw = struct.pack(f"<{len(values)}f", *values)
    elif dtype == mod.TENSOR_FLOAT16:
        raw = b"".join(struct.pack("<e", v) for v in values)
    else:
        raw = b""
    out.extend(mod._encode_field(9, 2, raw))
    return bytes(out)


def _make_value_info(name: str, dims: list[int], elem_type: int = mod.TENSOR_FLOAT) -> bytes:
    shape_buf = bytearray()
    for d in dims:
        dim_msg = mod._encode_field(1, 0, mod._encode_varint(d))
        shape_buf.extend(mod._encode_field(1, 2, dim_msg))
    tensor_type = (
        mod._encode_field(1, 0, mod._encode_varint(elem_type))
        + mod._encode_field(2, 2, bytes(shape_buf))
    )
    type_proto = mod._encode_field(1, 2, tensor_type)
    return mod._encode_field(1, 2, name.encode("utf-8")) + mod._encode_field(2, 2, type_proto)


def _make_node(op_type: str, inputs: list[str], outputs: list[str], name: str = "", domain: str = "") -> bytes:
    out = bytearray()
    for i in inputs:
        out.extend(mod._encode_field(1, 2, i.encode("utf-8")))
    for o in outputs:
        out.extend(mod._encode_field(2, 2, o.encode("utf-8")))
    if name:
        out.extend(mod._encode_field(3, 2, name.encode("utf-8")))
    out.extend(mod._encode_field(4, 2, op_type.encode("utf-8")))
    if domain:
        out.extend(mod._encode_field(7, 2, domain.encode("utf-8")))
    return bytes(out)


def _make_synthetic_onnx(
    *,
    opset: int = 16,
    op_type: str = "MatMul",
    domain: str = "",
    w_values: list[float] | None = None,
    extra_inits: list[bytes] | None = None,
) -> bytes:
    if w_values is None:
        w_values = [((i % 17) - 8) * 0.05 for i in range(16 * 8)]
    b_values = [0.1 * i for i in range(8)]

    graph = bytearray()
    graph.extend(mod._encode_field(1, 2, _make_node(op_type, ["x", "W"], ["mm"], "node_mm", domain)))
    graph.extend(mod._encode_field(1, 2, _make_node("Add", ["mm", "B"], ["y"], "node_add")))
    graph.extend(mod._encode_field(2, 2, b"test_graph"))
    graph.extend(mod._encode_field(5, 2, _make_tensor_proto("W", [16, 8], w_values)))
    graph.extend(mod._encode_field(5, 2, _make_tensor_proto("B", [8], b_values)))
    for ei in extra_inits or []:
        graph.extend(mod._encode_field(5, 2, ei))
    graph.extend(mod._encode_field(11, 2, _make_value_info("x", [1, 16])))
    graph.extend(mod._encode_field(12, 2, _make_value_info("y", [1, 8])))

    opset_msg = mod._encode_field(1, 2, b"") + mod._encode_field(2, 0, mod._encode_varint(opset))
    model = bytearray()
    model.extend(mod._encode_field(1, 0, mod._encode_varint(8)))  # ir_version=8
    model.extend(mod._encode_field(7, 2, bytes(graph)))
    model.extend(mod._encode_field(8, 2, opset_msg))
    return bytes(model)


class ConvertOcrFp16Tests(unittest.TestCase):
    def test_converts_2d_weights_keeps_1d_bias_and_is_idempotent(self) -> None:
        src = _make_synthetic_onnx()
        dst, stats = mod.convert_onnx_bytes_fp16b(src)

        self.assertEqual(stats.converted_initializers, 1)
        self.assertEqual(stats.skipped_initializers, 1)
        self.assertEqual(stats.skipped_reasons.get("low_ndim"), 1)
        self.assertLess(len(dst), len(src))
        self.assertIn("MatMul", stats.op_types)

        # 二次转换必须严格幂等（不生成 W__fp16__fp16）
        dst2, stats2 = mod.convert_onnx_bytes_fp16b(dst)
        self.assertEqual(stats2.converted_initializers, 0)
        self.assertEqual(stats2.already_fp16_initializers, 1)
        self.assertEqual(dst2, dst)

    def test_skips_overflow_and_non_finite_tensors_safely(self) -> None:
        overflow_w = _make_tensor_proto("W_big", [8, 8], [70000.0] * 64)
        nan_w = _make_tensor_proto("W_nan", [8, 8], [float("nan")] * 64)
        src = _make_synthetic_onnx(extra_inits=[overflow_w, nan_w])

        _dst, stats = mod.convert_onnx_bytes_fp16b(src)
        self.assertEqual(stats.converted_initializers, 1)
        self.assertEqual(stats.skipped_reasons.get("overflow_risk"), 1)
        self.assertEqual(stats.skipped_reasons.get("non_finite"), 1)

    def test_blocks_low_opset_and_disallowed_ops(self) -> None:
        low_opset = _make_synthetic_onnx(opset=7)
        with self.assertRaisesRegex(mod.OcrFp16ConversionError, "opset"):
            mod.convert_onnx_bytes_fp16b(low_opset)

        bad_op = _make_synthetic_onnx(op_type="CustomUnsupportedOp", domain="com.custom")
        with self.assertRaisesRegex(mod.OcrFp16ConversionError, "白名单"):
            mod.convert_onnx_bytes_fp16b(bad_op)

    def test_update_manifest_preserves_version_and_updates_hashes(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            manifest_p = Path(td) / "manifest.json"
            manifest_p.write_text(
                json.dumps(
                    {
                        "name": "petitmeow-resource",
                        "version": "0.3.7-beta.2",
                        "models": [
                            {"path": "resource/model/ocr/det.onnx", "size": 100, "sha256": "0" * 64},
                            {"path": "resource/model/ocr/keys.txt", "size": 50, "sha256": "1" * 64},
                        ],
                    },
                    indent=2,
                )
                + "\n",
                encoding="utf-8",
            )
            n = mod.update_manifest_model_entries(
                manifest_p,
                {"resource/model/ocr/det.onnx": (55, "a" * 64)},
            )
            self.assertEqual(n, 1)
            reloaded = json.loads(manifest_p.read_text(encoding="utf-8"))
            self.assertEqual(reloaded["version"], "0.3.7-beta.2")
            self.assertEqual(reloaded["models"][0]["size"], 55)
            self.assertEqual(reloaded["models"][0]["sha256"], "a" * 64)
            self.assertEqual(reloaded["models"][1]["sha256"], "1" * 64)

    def test_onnxruntime_end_to_end_when_available(self) -> None:
        try:
            import numpy as np  # type: ignore[import-not-found]
            import onnxruntime as ort  # type: ignore[import-not-found]
        except ImportError:
            self.skipTest("当前 Python 未安装 onnxruntime，跳过 ORT 推理测试")

        src = _make_synthetic_onnx()
        dst, stats = mod.convert_onnx_bytes_fp16b(src)
        self.assertEqual(stats.converted_initializers, 1)

        with tempfile.TemporaryDirectory() as td:
            p0 = Path(td) / "fp32.onnx"
            p1 = Path(td) / "fp16b.onnx"
            p0.write_bytes(src)
            p1.write_bytes(dst)
            s0 = ort.InferenceSession(str(p0), providers=["CPUExecutionProvider"])
            s1 = ort.InferenceSession(str(p1), providers=["CPUExecutionProvider"])
            x = np.linspace(-1.0, 1.0, 16, dtype=np.float32).reshape(1, 16)
            y0 = s0.run(None, {"x": x})[0]
            y1 = s1.run(None, {"x": x})[0]
            self.assertLess(float(np.max(np.abs(y0 - y1))), 1e-3)


if __name__ == "__main__":
    unittest.main(verbosity=2)
