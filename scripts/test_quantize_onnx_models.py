#!/usr/bin/env python3
"""纯标准库单元测试：覆盖 scripts/quantize_onnx_models.py 与 onnx_quant_families.py 全模型族契约。"""

from __future__ import annotations

import contextlib
import io
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

SCRIPTS_DIR = Path(__file__).resolve().parent
if str(SCRIPTS_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPTS_DIR))

import quantize_fish_det as qfd  # noqa: E402
import quantize_onnx_models as qom  # noqa: E402


def _build_synthetic_segment_nodes(*, with_norm: bool = True, shape_resize: bool = False) -> tuple[list[qfd.NodeSpec], list[str], list[str]]:
    """构造非硬编码改名 MobileNetV2-FPN 分割图，覆盖 Sub/Div、Depthwise 与尾层 Resize 拓扑。"""
    nodes: list[qfd.NodeSpec] = []
    cur = "images"
    if with_norm:
        nodes.append(qfd.NodeSpec("/Sub", "Sub", ("images", "mean"), ("norm_0",)))
        nodes.append(qfd.NodeSpec("/Div", "Div", ("norm_0", "std"), ("norm_1",)))
        cur = "norm_1"
    nodes.extend(
        [
            qfd.NodeSpec("/enc/s0/Conv", "Conv", (cur, "w0"), ("t0",), (32, 3, 3, 3)),
            qfd.NodeSpec("/enc/s0/Clip", "Clip", ("t0",), ("t0_c",)),
            # Depthwise 3x3 卷积，权重 [32, 1, 3, 3]
            qfd.NodeSpec("/enc/s1/dw/Conv", "Conv", ("t0_c", "w_dw1"), ("t1_dw",), (32, 1, 3, 3)),
            qfd.NodeSpec("/enc/s1/pw/Conv", "Conv", ("t1_dw", "w_pw1"), ("t1_pw",), (24, 32, 1, 1)),
            qfd.NodeSpec("/enc/s2/dw/Conv", "Conv", ("t1_pw", "w_dw2"), ("t2_dw",), (24, 1, 3, 3)),
            qfd.NodeSpec("/enc/s2/pw/Conv", "Conv", ("t2_dw", "w_pw2"), ("t2_pw",), (48, 24, 1, 1)),
            qfd.NodeSpec("/dec/fuse_prev/Conv", "Conv", ("t2_pw", "w_fp"), ("h0",), (32, 48, 3, 3)),
            qfd.NodeSpec("/dec/fuse_prev/Relu", "Relu", ("h0",), ("h0_r",)),
            qfd.NodeSpec("/dec/logits_conv/Conv", "Conv", ("h0_r", "w_cls"), ("cls_map",), (4, 32, 1, 1)),
        ]
    )
    if shape_resize:
        nodes.extend(
            [
                qfd.NodeSpec("/Shape_tail", "Shape", ("cls_map",), ("sh0",)),
                qfd.NodeSpec("/Slice_tail", "Slice", ("sh0",), ("sl0",)),
                qfd.NodeSpec("/Concat_tail", "Concat", ("sl0", "c_hw"), ("sz0",)),
                qfd.NodeSpec("/Resize_tail", "Resize", ("cls_map", "roi", "scales", "sz0"), ("logits",)),
            ]
        )
    else:
        nodes.append(qfd.NodeSpec("/Resize_out", "Resize", ("cls_map", "c_roi", "c_sizes"), ("logits",)))
    return nodes, ["logits"], ["images"]


def _build_synthetic_classify_nodes() -> tuple[list[qfd.NodeSpec], list[str], list[str]]:
    nodes = [
        qfd.NodeSpec("/backbone/c0/Conv", "Conv", ("input", "w0"), ("f0",), (16, 3, 3, 3)),
        qfd.NodeSpec("/backbone/c0/Relu", "Relu", ("f0",), ("f0_r",)),
        qfd.NodeSpec("/backbone/c1/Conv", "Conv", ("f0_r", "w1"), ("f1",), (32, 16, 3, 3)),
        qfd.NodeSpec("/backbone/c1/Relu", "Relu", ("f1",), ("f1_r",)),
        qfd.NodeSpec("/backbone/gap/AveragePool", "AveragePool", ("f1_r",), ("gap",)),
        qfd.NodeSpec("/head/Reshape", "Reshape", ("gap", "sh"), ("flat",)),
        qfd.NodeSpec("/head/Gemm", "Gemm", ("flat", "w_fc", "b_fc"), ("logits",)),
    ]
    return nodes, ["logits"], ["input"]


class PureStdlibAndCliTests(unittest.TestCase):
    def test_import_does_not_pull_heavy_ml_packages(self) -> None:
        code = (
            "import sys; sys.path.insert(0, r'" + str(SCRIPTS_DIR) + "'); "
            "import quantize_onnx_models, onnx_quant_families; "
            "loaded = [m for m in ('onnx', 'onnxruntime', 'numpy', 'PIL') if m in sys.modules]; "
            "assert not loaded, f'unexpected eager imports: {loaded}'"
        )
        proc = subprocess.run([sys.executable, "-c", code], capture_output=True, text=True, check=False)
        self.assertEqual(proc.returncode, 0, msg=proc.stderr)

    def test_model_spec_resolution_and_variant_naming(self) -> None:
        for mid in (
            "fish_det",
            "coastal_seg",
            "inland_seg",
            "inland_seg_v7",
            "inland_seg_v4",
            "chop_tile_seg",
            "beach_seg",
            "reticle_cls",
            "beachcombing_det",
            "beachcombing_det_crop",
        ):
            p = Path(f"/tmp/{mid}.onnx")
            spec = qom.resolve_model_spec(None, p, None)
            self.assertEqual(spec.model_id, mid)
            self.assertEqual(qom.default_int8_filename(p), f"{mid}_int8.onnx")

        self.assertEqual(qom.default_int8_filename(Path("fish_det_int8.onnx")), "fish_det_int8.onnx")
        with self.assertRaises(ValueError):
            qom.resolve_model_spec("fish_det", Path("fish_det.onnx"), "segment")
        with self.assertRaises(ValueError):
            qom.resolve_model_spec(None, Path("unknown_custom.onnx"), None)
        custom = qom.resolve_model_spec(None, Path("unknown_custom.onnx"), "segment")
        self.assertEqual(custom.family, "segment")

    def test_cli_help_and_dry_run_all_families(self) -> None:
        proc = subprocess.run(
            [sys.executable, str(SCRIPTS_DIR / "quantize_onnx_models.py"), "--help"],
            capture_output=True,
            text=True,
            check=False,
        )
        self.assertEqual(proc.returncode, 0, msg=proc.stderr)
        self.assertIn("--model-id", proc.stdout)
        self.assertIn("--calib-manifest", proc.stdout)
        self.assertIn("--auto-tune", proc.stdout)

        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            img_dir = root / "imgs"
            img_dir.mkdir()
            for i in range(5):
                (img_dir / f"f_{i:02d}.png").write_bytes(b"png")
            manifest = root / "reticle_manifest.json"
            manifest.write_text(
                json.dumps({"samples": [{"path": "imgs/f_00.png", "cx": 100, "cy": 80, "ui_scale": 1.0}]}),
                encoding="utf-8",
            )

            cases = [
                ("beach_seg.onnx", "segment", "early6-head", [1, 3, 192, 320], None),
                ("inland_seg.onnx", "segment", "shallow-decoder", [1, 3, 288, 480], None),
                ("beachcombing_det.onnx", "detect", "early-p3cls-head-tail", [1, 3, 544, 960], None),
                ("reticle_cls.onnx", "classify", "stem-head", [1, 3, 96, 96], manifest),
            ]
            for fname, fam, exp_excl, exp_shape, mf in cases:
                fake_m = root / fname
                fake_m.write_bytes(b"01234567" * 8)
                argv = ["--input", str(fake_m), "--threads", "1,2", "--dry-run"]
                if mf is not None:
                    argv.extend(["--calib-manifest", str(mf), "--eval-manifest", str(mf)])
                else:
                    argv.extend(["--calib-dir", str(img_dir), "--max-calib", "3"])
                buf = io.StringIO()
                with contextlib.redirect_stdout(buf):
                    rc = qom.main(argv)
                self.assertEqual(rc, 0)
                payload = json.loads(buf.getvalue())
                self.assertEqual(payload["family"], fam)
                self.assertEqual(payload["exclude_preset"], exp_excl)
                self.assertEqual(payload["input_shape"], exp_shape)
                self.assertEqual(payload["output_name"], fname.replace(".onnx", "_int8.onnx"))


class TopologyAndExclusionTests(unittest.TestCase):
    def test_builtin_sub_div_detection(self) -> None:
        nodes_norm, _, ins = _build_synthetic_segment_nodes(with_norm=True)
        info = qom.detect_builtin_input_norm(nodes_norm, ins)
        self.assertTrue(info["has_builtin_sub_div"])
        self.assertEqual(info["norm_nodes"], ["/Sub", "/Div"])

        nodes_plain, _, ins2 = _build_synthetic_segment_nodes(with_norm=False)
        info2 = qom.detect_builtin_input_norm(nodes_plain, ins2)
        self.assertFalse(info2["has_builtin_sub_div"])
        self.assertEqual(info2["norm_nodes"], [])

    def test_segment_exclude_presets_and_depthwise(self) -> None:
        nodes, outs, ins = _build_synthetic_segment_nodes(with_norm=True, shape_resize=True)

        stem_head = qom.identify_segment_exclude_nodes(nodes, outs, ins, preset="stem-head")
        self.assertTrue(stem_head["has_builtin_sub_div"])
        for must_have in ("/Sub", "/Div", "/enc/s0/Conv", "/dec/logits_conv/Conv", "/Resize_tail", "/Shape_tail"):
            self.assertIn(must_have, stem_head["exclude_nodes"])
        self.assertNotIn("/enc/s1/dw/Conv", stem_head["exclude_nodes"])
        self.assertNotIn("/dec/fuse_prev/Conv", stem_head["exclude_nodes"])

        early_head = qom.identify_segment_exclude_nodes(nodes, outs, ins, preset="early-head")
        self.assertIn("/enc/s1/dw/Conv", early_head["exclude_nodes"])
        self.assertIn("/enc/s1/pw/Conv", early_head["exclude_nodes"])
        self.assertIn("/dec/fuse_prev/Conv", early_head["exclude_nodes"])
        self.assertNotIn("/enc/s2/dw/Conv", early_head["exclude_nodes"])

        dw_head = qom.identify_segment_exclude_nodes(nodes, outs, ins, preset="early-dw-head")
        self.assertIn("/enc/s2/dw/Conv", dw_head["exclude_nodes"])
        self.assertNotIn("/enc/s2/pw/Conv", dw_head["exclude_nodes"])

        # early-decoder：验证从首个 Resize 及其 1x1 侧向投影起的解码器与紧随激活 Clip/Relu 均受保护。
        nodes_fpn = [
            qfd.NodeSpec("/Sub", "Sub", ("images", "mean"), ("n0",)),
            qfd.NodeSpec("/Div", "Div", ("n0", "std"), ("n1",)),
            qfd.NodeSpec("/enc/c0/Conv", "Conv", ("n1", "w0"), ("e0",), (32, 3, 3, 3)),
            qfd.NodeSpec("/enc/c0/Clip", "Clip", ("e0",), ("e0_c",)),
            qfd.NodeSpec("/enc/deep/Conv", "Conv", ("e0_c", "wd"), ("ed",), (160, 32, 3, 3)),
            qfd.NodeSpec("/lat/Conv", "Conv", ("ed", "wl"), ("lat",), (48, 160, 1, 1)),
            qfd.NodeSpec("/Resize_0", "Resize", ("lat", "roi", "sc"), ("up0",)),
            qfd.NodeSpec("/smooth/Conv", "Conv", ("up0", "ws"), ("sm",), (48, 48, 3, 3)),
            qfd.NodeSpec("/head/Conv", "Conv", ("sm", "wh"), ("out_map",), (4, 48, 1, 1)),
            qfd.NodeSpec("/Resize_1", "Resize", ("out_map", "roi", "sc"), ("logits",)),
        ]
        dec_res = qom.identify_segment_exclude_nodes(nodes_fpn, ["logits"], ["images"], preset="early-decoder")
        for must_have in ("/Sub", "/Div", "/enc/c0/Conv", "/enc/c0/Clip", "/lat/Conv", "/Resize_0", "/smooth/Conv", "/head/Conv", "/Resize_1"):
            self.assertIn(must_have, dec_res["exclude_nodes"])
        # 注意该迷你图总共仅 5 个 Conv（<=6），追加足够深层后验证中间编码器不被误排。
        deep_nodes = list(nodes_fpn[:4]) + [
            qfd.NodeSpec(f"/enc/mid{i}/Conv", "Conv", (f"m{i}", f"wm{i}"), (f"m{i+1}",), (64, 64, 3, 3))
            for i in range(8)
        ] + [
            qfd.NodeSpec("/lat/Conv", "Conv", ("m8", "wl"), ("lat",), (48, 64, 1, 1)),
            qfd.NodeSpec("/Resize_0", "Resize", ("lat", "roi", "sc"), ("up0",)),
            qfd.NodeSpec("/smooth/Conv", "Conv", ("up0", "ws"), ("sm",), (48, 48, 3, 3)),
            qfd.NodeSpec("/head/Conv", "Conv", ("sm", "wh"), ("logits",), (4, 48, 1, 1)),
        ]
        # 衔接 e0_c -> m0
        deep_nodes[4] = qfd.NodeSpec("/enc/mid0/Conv", "Conv", ("e0_c", "wm0"), ("m1",), (64, 32, 3, 3))
        dec_res2 = qom.identify_segment_exclude_nodes(deep_nodes, ["logits"], ["images"], preset="early-decoder")
        self.assertIn("/lat/Conv", dec_res2["exclude_nodes"])
        self.assertIn("/Resize_0", dec_res2["exclude_nodes"])
        self.assertIn("/head/Conv", dec_res2["exclude_nodes"])
        self.assertNotIn("/enc/mid7/Conv", dec_res2["exclude_nodes"])

        e6_res = qom.identify_segment_exclude_nodes(deep_nodes, ["logits"], ["images"], preset="early6-head")
        self.assertIn("/enc/mid4/Conv", e6_res["exclude_nodes"])
        self.assertIn("/smooth/Conv", e6_res["exclude_nodes"])
        self.assertIn("/head/Conv", e6_res["exclude_nodes"])
        self.assertNotIn("/enc/mid7/Conv", e6_res["exclude_nodes"])
        self.assertNotIn("/lat/Conv", e6_res["exclude_nodes"])
        self.assertNotIn("/Resize_0", e6_res["exclude_nodes"])

        # shallow-decoder：保护拓扑序前 27 个编码 Conv 与完整 FPN 解码器，深层第 28+ 编码 Conv 正常量化。
        very_deep = list(nodes_fpn[:4]) + [
            qfd.NodeSpec(
                f"/enc/d{i}/Conv",
                "Conv",
                ("e0_c" if i == 0 else f"d{i}", f"wd{i}"),
                (f"d{i+1}",),
                (64, 32 if i == 0 else 64, 3, 3),
            )
            for i in range(32)
        ] + [
            qfd.NodeSpec("/lat/Conv", "Conv", ("d32", "wl"), ("lat",), (48, 64, 1, 1)),
            qfd.NodeSpec("/Resize_0", "Resize", ("lat", "roi", "sc"), ("up0",)),
            qfd.NodeSpec("/smooth/Conv", "Conv", ("up0", "ws"), ("sm",), (48, 48, 3, 3)),
            qfd.NodeSpec("/head/Conv", "Conv", ("sm", "wh"), ("logits",), (4, 48, 1, 1)),
        ]
        sh_res = qom.identify_segment_exclude_nodes(very_deep, ["logits"], ["images"], preset="shallow-decoder")
        self.assertIn("/enc/d25/Conv", sh_res["exclude_nodes"])  # 第 27 个 Conv（含 c0）
        self.assertNotIn("/enc/d26/Conv", sh_res["exclude_nodes"])  # 第 28 个 Conv 参与 INT8 量化
        self.assertNotIn("/enc/d31/Conv", sh_res["exclude_nodes"])
        self.assertIn("/lat/Conv", sh_res["exclude_nodes"])
        self.assertIn("/Resize_0", sh_res["exclude_nodes"])
        self.assertIn("/head/Conv", sh_res["exclude_nodes"])

    def test_classify_exclude_presets(self) -> None:
        nodes, outs, ins = _build_synthetic_classify_nodes()
        head_only = qom.identify_classify_exclude_nodes(nodes, outs, ins, preset="head")
        self.assertIn("/head/Gemm", head_only["exclude_nodes"])
        self.assertIn("/head/Reshape", head_only["exclude_nodes"])
        self.assertIn("/backbone/gap/AveragePool", head_only["exclude_nodes"])
        self.assertNotIn("/backbone/c0/Conv", head_only["exclude_nodes"])

        stem_head = qom.identify_classify_exclude_nodes(nodes, outs, ins, preset="stem-head")
        self.assertIn("/backbone/c0/Conv", stem_head["exclude_nodes"])
        self.assertNotIn("/backbone/c1/Conv", stem_head["exclude_nodes"])

    def test_detect_early_p3_head_tail_covers_both_p3_branches(self) -> None:
        nodes = [
            qfd.NodeSpec("/model.0/conv/Conv", "Conv", ("images", "w0"), ("t0",), (16, 3, 3, 3)),
            qfd.NodeSpec("/model.1/conv/Conv", "Conv", ("t0", "w1"), ("t1",), (32, 16, 3, 3)),
            qfd.NodeSpec("/model.2/cv1/conv/Conv", "Conv", ("t1", "w2"), ("t2",), (32, 32, 1, 1)),
            qfd.NodeSpec("/model.22/cv2.0/cv2.0.0/conv/Conv", "Conv", ("t2", "w20"), ("b0_mid",), (64, 32, 3, 3)),
            qfd.NodeSpec("/model.22/cv2.0/cv2.0.2/Conv", "Conv", ("b0_mid", "w22"), ("b0",), (64, 64, 1, 1)),
            qfd.NodeSpec("/model.22/cv3.0/cv3.0.0/conv/Conv", "Conv", ("t2", "w30"), ("c0_mid",), (64, 32, 3, 3)),
            qfd.NodeSpec("/model.22/cv3.0/cv3.0.2/Conv", "Conv", ("c0_mid", "w32"), ("c0",), (15, 64, 1, 1)),
            qfd.NodeSpec("/model.22/Reshape_0", "Reshape", ("b0",), ("rb0",)),
            qfd.NodeSpec("/model.22/Reshape_1", "Reshape", ("c0",), ("rc0",)),
            qfd.NodeSpec("/model.22/Concat_c", "Concat", ("rc0",), ("cat_c",)),
            qfd.NodeSpec("/model.22/Sigmoid", "Sigmoid", ("cat_c",), ("sig_c",)),
            qfd.NodeSpec("/model.22/Concat_out", "Concat", ("rb0", "sig_c"), ("output0",)),
        ]
        res = qom.identify_detect_exclude_nodes(nodes, ["output0"], ["images"], preset="early-p3-head-tail")
        self.assertIn("/model.22/cv2.0/cv2.0.0/conv/Conv", res["exclude_nodes"])
        self.assertIn("/model.22/cv3.0/cv3.0.0/conv/Conv", res["exclude_nodes"])
        self.assertIn("/model.0/conv/Conv", res["exclude_nodes"])


class ParityMetricsAndCanonicalizerTests(unittest.TestCase):
    def test_inland_seg_v6_four_class_spec_and_decode(self) -> None:
        spec = qom.MODEL_SPECS["inland_seg"]
        self.assertEqual((spec.input_w, spec.input_h, spec.num_classes), (480, 288, 4))
        self.assertEqual(spec.class_names, ("background", "white_line", "inland_water", "tilled_soil"))
        self.assertEqual(spec.seg_decode_mode, "threshold_open")
        self.assertEqual(spec.seg_open_classes, (2, 3))
        try:
            import numpy as np  # type: ignore[import-not-found]
        except ImportError:
            return
        # 5x5 四类 logits：验证 1px 白线不做开运算被保留，成片水域/土路保留，孤立土路噪点被开运算清除。
        logits = np.full((1, 4, 5, 5), -4.0, dtype=np.float32)
        logits[0, 0, :, :] = 4.0  # background
        logits[0, 1, 2, 1:4] = 8.0  # 1px 细白线
        logits[0, 2, 0:2, 0:2] = 8.0  # 成片水域
        logits[0, 3, 3:5, 3:5] = 8.0  # 成片耕土
        logits[0, 3, 0, 4] = 8.0  # 孤立 1px 耕土噪点（应被开运算抹除）
        prod, det = qom.decode_segment_logits_numpy(logits, spec)
        self.assertEqual(int(prod[2, 2]), 1)
        self.assertEqual(int(prod[0, 0]), 2)
        self.assertEqual(int(prod[4, 4]), 3)
        self.assertEqual(int(prod[0, 4]), 0)
        self.assertEqual(int(det["argmax_mask"][0, 4]), 3)

    def test_segmentation_parity_metrics(self) -> None:
        # 2 帧 x 4 像素，3 类：第 1 帧全一致，第 2 帧有 1 像素从 class 1 错判为 class 2。
        ref = [[0, 0, 1, 1], [0, 1, 1, 2]]
        cand = [[0, 0, 1, 1], [0, 1, 2, 2]]
        res = qom.evaluate_segmentation_parity(ref, cand, num_classes=3, class_names=("other", "ocean", "pier"))
        self.assertAlmostEqual(res["pixel_agreement"], 7.0 / 8.0, places=6)
        self.assertAlmostEqual(res["per_class_iou"]["other"], 1.0, places=6)
        self.assertAlmostEqual(res["per_class_iou"]["ocean"], 3.0 / 4.0, places=6)
        self.assertAlmostEqual(res["per_class_iou"]["pier"], 1.0 / 2.0, places=6)
        self.assertAlmostEqual(res["miou_present_classes"], (1.0 + 0.75 + 0.5) / 3.0, places=6)
        self.assertAlmostEqual(res["max_frame_ratio_abs_diff"], 0.25, places=6)

    def test_classification_parity_and_3class_confusion(self) -> None:
        # 4 类: none(0), miss(1 空心白圈), solid(2 实心白圈), red(3 红叉)
        ref = [
            [5.0, 0.0, 0.0, 0.0],  # none -> 3cls 0 (no_circle)
            [0.0, 5.0, 0.0, 0.0],  # miss -> 3cls 1 (white_circle)
            [0.0, 0.0, 5.0, 0.0],  # solid -> 3cls 1 (white_circle)
            [0.0, 0.0, 0.0, 5.0],  # red -> 3cls 2 (red_cross)
        ]
        cand = [
            [4.8, 0.1, 0.0, 0.0],  # none (同意)
            [0.0, 4.9, 5.1, 0.0],  # solid (4类分歧 miss->solid，但 3类仍为 white_circle 一致)
            [0.0, 0.0, 5.2, 0.0],  # solid (同意)
            [0.0, 0.0, 0.0, 4.9],  # red (同意)
        ]
        res = qom.evaluate_classification_parity(ref, cand)
        self.assertAlmostEqual(res["top1_agreement"], 0.75, places=6)
        self.assertAlmostEqual(res["three_class_top1_agreement"], 1.0, places=6)
        self.assertEqual(res["confusion_matrix"][1][2], 1)
        self.assertEqual(res["three_class_confusion_matrix"], [[1, 0, 0], [0, 2, 0], [0, 0, 1]])
        self.assertGreater(res["max_prob_abs_diff"], 0.4)

    def test_parity_gates(self) -> None:
        self.assertTrue(qom.meets_parity_gate("detect", {"detection_agreement_rate": 0.96, "f1": 0.97, "gold_recall": 1.0})[0])
        self.assertFalse(qom.meets_parity_gate("detect", {"detection_agreement_rate": 0.96, "f1": 0.97, "gold_recall": 0.9})[0])
        self.assertTrue(qom.meets_parity_gate("segment", {"miou_present_classes": 0.97, "pixel_agreement": 0.99})[0])
        self.assertFalse(qom.meets_parity_gate("segment", {"miou_present_classes": 0.92, "pixel_agreement": 0.99})[0])
        self.assertTrue(qom.meets_parity_gate("classify", {"top1_agreement": 0.995, "max_prob_abs_diff": 0.02})[0])
        self.assertFalse(qom.meets_parity_gate("classify", {"top1_agreement": 0.98, "max_prob_abs_diff": 0.02})[0])

    def test_dataset_hygiene_exact_overlap_and_near_dup_mad(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            f_calib_a = root / "calib_a.bin"
            f_calib_b = root / "calib_b.bin"
            f_eval_dup = root / "eval_dup.bin"
            f_eval_uniq = root / "eval_uniq.bin"
            f_calib_a.write_bytes(b"frame-alpha-content")
            f_calib_b.write_bytes(b"frame-beta-content")
            f_eval_dup.write_bytes(b"frame-alpha-content")  # 与 calib_a 同内容不同路径
            f_eval_uniq.write_bytes(b"frame-gamma-unique")

            # 1) 纯 stdlib 精确路径与 SHA-256 重叠检测（不依赖 PIL/numpy）
            h_exact = qom.check_dataset_hygiene(
                [{"path": f_calib_a}, {"path": f_calib_b}],
                [{"path": f_calib_a}, {"path": f_eval_dup}, {"path": f_eval_uniq}],
                compute_visual=False,
            )
            self.assertEqual(h_exact["exact_path_overlap"], 1)
            self.assertEqual(h_exact["exact_sha256_overlap"], 2)
            self.assertIsNone(h_exact["near_dup_mad_lt_5_count"])

            # 2) 若安装了 numpy + PIL，进一步验证 64x36 RGB 最近邻 MAD 近重复计数与阈值边界
            try:
                import numpy as np  # type: ignore[import-not-found]
                from PIL import Image  # type: ignore[import-not-found]
            except ImportError:
                return

            img_c = root / "c0.png"
            img_near = root / "e_near.png"
            img_far = root / "e_far.png"
            base = np.full((72, 128, 3), 100, dtype=np.uint8)
            near = np.full((72, 128, 3), 102, dtype=np.uint8)  # MAD == 2.0 < 5.0
            far = np.full((72, 128, 3), 140, dtype=np.uint8)  # MAD == 40.0 >= 5.0
            Image.fromarray(base).save(img_c)
            Image.fromarray(near).save(img_near)
            Image.fromarray(far).save(img_far)

            h_vis = qom.check_dataset_hygiene([{"path": img_c}], [{"path": img_near}, {"path": img_far}])
            self.assertEqual(h_vis["exact_path_overlap"], 0)
            self.assertEqual(h_vis["exact_sha256_overlap"], 0)
            self.assertEqual(h_vis["near_dup_mad_lt_5_count"], 1)
            self.assertAlmostEqual(h_vis["min_cross_split_mad"], 2.0, places=2)

            # 3) --strict-gate 在存在跨切分内容泄露时必须提前拦截（返回码 4）
            calib_list = root / "calib.txt"
            eval_list = root / "eval.txt"
            calib_list.write_text(f"{img_c}\n", encoding="utf-8")
            eval_list.write_text(f"{img_c}\n", encoding="utf-8")
            fake_model = root / "fish_det.onnx"
            fake_model.write_bytes(b"not-used-before-hygiene-fail")
            buf_err = io.StringIO()
            with contextlib.redirect_stderr(buf_err):
                rc = qom.main(
                    [
                        "--input",
                        str(fake_model),
                        "--model-id",
                        "fish_det",
                        "--calib-list",
                        str(calib_list),
                        "--eval-list",
                        str(eval_list),
                        "--strict-gate",
                    ]
                )
            self.assertEqual(rc, 4)
            self.assertIn("cross-split dataset leakage", buf_err.getvalue())

    def test_numpy_preprocess_and_fp16_canonicalize_if_ml_present(self) -> None:
        try:
            import numpy as np  # type: ignore[import-not-found]
            import onnx  # type: ignore[import-not-found]
            from onnx import TensorProto, helper, numpy_helper  # type: ignore[import-not-found]
        except ImportError:
            self.skipTest("numpy/onnx not installed in pure-stdlib test env")

        # 1) resize_area_exact_numpy：4x4 块平均下采样至 2x2
        img = np.zeros((4, 4, 3), dtype=np.uint8)
        img[:2, :2, 0] = 100
        img[:2, 2:, 0] = 200
        small = qom.resize_area_exact_numpy(img, 2, 2)
        self.assertEqual(small.shape, (2, 2, 3))
        self.assertEqual(int(small[0, 0, 0]), 100)
        self.assertEqual(int(small[0, 1, 0]), 200)

        # 2) morph_open_cross3_numpy：消除孤立单点，保留贴左边缘 2x2 前景块
        mask = np.zeros((5, 5), dtype=bool)
        mask[2, 2] = True  # 孤立点应被开运算清除
        mask[0:2, 0:2] = True  # 贴左上角应保留
        opened = qom.morph_open_cross3_numpy(mask)
        self.assertFalse(bool(opened[2, 2]))
        self.assertTrue(bool(opened[0, 0]))

        # 3) decode_yolo_output 15 类 [1,19,2] 与转置 [1,2,19] 一致
        meta = qfd.compute_letterbox_meta(1280, 720, input_w=960, input_h=544)
        mat = np.zeros((1, 19, 2), dtype=np.float32)
        mat[0, :4, 0] = [480.0, 272.0, 80.0, 60.0]
        mat[0, 4 + 13, 0] = 0.72
        d_cf = qom.decode_yolo_output(mat, meta, num_classes=15, conf_default=0.25)
        d_cl = qom.decode_yolo_output(mat.transpose(0, 2, 1), meta, num_classes=15, conf_default=0.25)
        self.assertEqual(len(d_cf), 1)
        self.assertEqual(d_cf[0].class_id, 13)
        self.assertEqual(d_cf, d_cl)

        # 4) canonicalize_fp16_model_to_fp32：去除边界 Cast 并将 FP16 权重升回 FP32
        w16 = numpy_helper.from_array(np.ones((2, 3, 1, 1), dtype=np.float16), name="w")
        graph = helper.make_graph(
            [
                helper.make_node("Cast", ["images"], ["images_fp16"], to=TensorProto.FLOAT16, name="cast_in"),
                helper.make_node("Conv", ["images_fp16", "w"], ["out_fp16"], name="/conv0"),
                helper.make_node("Cast", ["out_fp16"], ["output0"], to=TensorProto.FLOAT, name="cast_out"),
            ],
            "fp16_toy",
            [helper.make_tensor_value_info("images", TensorProto.FLOAT, [1, 3, 4, 4])],
            [helper.make_tensor_value_info("output0", TensorProto.FLOAT, [1, 2, 4, 4])],
            initializer=[w16],
        )
        m = helper.make_model(graph, opset_imports=[helper.make_opsetid("", 13)])
        prop = m.metadata_props.add()
        prop.key = "imgsz"
        prop.value = "[4, 4]"
        m32, converted = qom.canonicalize_fp16_model_to_fp32(m)
        self.assertTrue(converted)
        self.assertEqual([n.op_type for n in m32.graph.node], ["Conv"])
        self.assertEqual(m32.graph.node[0].input[0], "images")
        self.assertEqual(m32.graph.node[0].output[0], "output0")
        self.assertEqual(m32.graph.initializer[0].data_type, TensorProto.FLOAT)
        onnx.checker.check_model(m32)

    def test_strip_unused_opset_imports_and_quant_scheme_metadata(self) -> None:
        try:
            import onnx  # type: ignore[import-not-found]
            from onnx import TensorProto, helper  # type: ignore[import-not-found]
        except Exception as exc:  # pragma: no cover
            self.skipTest(f"onnx unavailable: {exc}")

        graph = helper.make_graph(
            [helper.make_node("Relu", ["x"], ["y"], name="r0")],
            "opset_toy",
            [helper.make_tensor_value_info("x", TensorProto.FLOAT, [1, 2])],
            [helper.make_tensor_value_info("y", TensorProto.FLOAT, [1, 2])],
        )
        m = helper.make_model(
            graph,
            opset_imports=[helper.make_opsetid("", 13), helper.make_opsetid("ai.onnx.ml", 5)],
        )
        removed = qom.strip_unused_opset_imports(m)
        self.assertEqual(removed, ["ai.onnx.ml"])
        self.assertEqual([o.domain for o in m.opset_import], [""])

        # 控制流子图（If）内引用的非默认域必须保留，仅剥离真正未引用的冗余域。
        sub_then = helper.make_graph(
            [helper.make_node("CustomOp", ["x"], ["y"], domain="com.custom")],
            "then_g",
            [],
            [helper.make_tensor_value_info("y", TensorProto.FLOAT, [1, 2])],
        )
        sub_else = helper.make_graph(
            [helper.make_node("Relu", ["x"], ["y"])],
            "else_g",
            [],
            [helper.make_tensor_value_info("y", TensorProto.FLOAT, [1, 2])],
        )
        if_graph = helper.make_graph(
            [helper.make_node("If", ["cond"], ["y"], then_branch=sub_then, else_branch=sub_else)],
            "if_parent",
            [
                helper.make_tensor_value_info("cond", TensorProto.BOOL, []),
                helper.make_tensor_value_info("x", TensorProto.FLOAT, [1, 2]),
            ],
            [helper.make_tensor_value_info("y", TensorProto.FLOAT, [1, 2])],
        )
        m_if = helper.make_model(
            if_graph,
            opset_imports=[
                helper.make_opsetid("", 13),
                helper.make_opsetid("com.custom", 1),
                helper.make_opsetid("ai.onnx.ml", 5),
            ],
        )
        removed_if = qom.strip_unused_opset_imports(m_if)
        self.assertEqual(removed_if, ["ai.onnx.ml"])
        self.assertEqual([o.domain for o in m_if.opset_import], ["", "com.custom"])

        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            dst = root / "out.onnx"
            m2 = helper.make_model(
                graph,
                opset_imports=[helper.make_opsetid("", 13), helper.make_opsetid("ai.onnx.ml", 5)],
            )
            onnx.save(m2, str(dst))
            removed2 = qom._finalize_exported_model(m2, dst, "s8s8")
            self.assertEqual(removed2, ["ai.onnx.ml"])
            reloaded = onnx.load(str(dst))
            self.assertEqual([o.domain for o in reloaded.opset_import], [""])
            meta = {p.key: p.value for p in reloaded.metadata_props}
            self.assertEqual(meta.get("petit.quant_scheme"), "s8s8")

            img_dir = root / "imgs"
            img_dir.mkdir()
            (img_dir / "f_00.png").write_bytes(b"png")
            buf = io.StringIO()
            with contextlib.redirect_stdout(buf):
                rc = qom.main(
                    ["--input", str(dst), "--model-id", "coastal_seg", "--quant-scheme", "s8s8",
                     "--calib-dir", str(img_dir), "--dry-run"]
                )
            self.assertEqual(rc, 0)
            payload = json.loads(buf.getvalue())
            self.assertEqual(payload["mode"], "qdq-s8s8")
            self.assertEqual(payload["quant_scheme"], "s8s8")


class Avx2SaturationGuardrailAndReduceRangeTests(unittest.TestCase):
    def test_cli_reduce_range_and_dry_run_advisory(self) -> None:
        proc = subprocess.run(
            [sys.executable, str(SCRIPTS_DIR / "quantize_onnx_models.py"), "--help"],
            capture_output=True,
            text=True,
            check=False,
        )
        self.assertEqual(proc.returncode, 0, msg=proc.stderr)
        self.assertIn("--reduce-range", proc.stdout)

        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            img_dir = root / "imgs"
            img_dir.mkdir()
            (img_dir / "f_00.png").write_bytes(b"png")
            fake_m = root / "coastal_seg.onnx"
            fake_m.write_bytes(b"01234567" * 8)

            # 1) 默认 qdq-u8s8 + reduce_range=False：dry-run 必须输出 AVX2 饱和提示
            buf = io.StringIO()
            with contextlib.redirect_stdout(buf):
                rc = qom.main(["--input", str(fake_m), "--calib-dir", str(img_dir), "--dry-run"])
            self.assertEqual(rc, 0)
            plan_u8s8 = json.loads(buf.getvalue())
            self.assertFalse(plan_u8s8["reduce_range"])
            self.assertIn("avx2_saturation_advisory", plan_u8s8)
            self.assertIn("VPMADDUBSW", plan_u8s8["avx2_saturation_advisory"])

            # 2) 开启 --reduce-range (U8S7)：dry-run 标记 reduce_range=True 且无饱和告警
            buf2 = io.StringIO()
            with contextlib.redirect_stdout(buf2):
                rc2 = qom.main(["--input", str(fake_m), "--calib-dir", str(img_dir), "--reduce-range", "--dry-run"])
            self.assertEqual(rc2, 0)
            plan_u8s7 = json.loads(buf2.getvalue())
            self.assertTrue(plan_u8s7["reduce_range"])
            self.assertNotIn("avx2_saturation_advisory", plan_u8s7)

            # 3) qdq-s8s8：不使用无符号x有符号路径，无 U8S8 AVX2 饱和提示
            buf3 = io.StringIO()
            with contextlib.redirect_stdout(buf3):
                rc3 = qom.main(["--input", str(fake_m), "--mode", "qdq-s8s8", "--calib-dir", str(img_dir), "--dry-run"])
            self.assertEqual(rc3, 0)
            plan_s8s8 = json.loads(buf3.getvalue())
            self.assertNotIn("avx2_saturation_advisory", plan_s8s8)

        # 纯 stdlib 告警构造分支覆盖
        self.assertIsNone(qom.build_avx2_saturation_warning(mode="qdq-s8s8", reduce_range=False, max_abs_weight=127, risky_pairs=10, total_pairs=100))
        self.assertIsNone(qom.build_avx2_saturation_warning(mode="qdq-u8s8", reduce_range=True, max_abs_weight=64, risky_pairs=0, total_pairs=100))
        bad_rr = qom.build_avx2_saturation_warning(mode="qdq-u8s8", reduce_range=True, max_abs_weight=90, risky_pairs=2, total_pairs=100)
        self.assertIsNotNone(bad_rr)
        self.assertIn("max_abs_weight=90", bad_rr or "")
        hi_msg = qom.build_avx2_saturation_warning(
            mode="qdq-u8s8", reduce_range=False, max_abs_weight=127, risky_pairs=5, total_pairs=50,
            sampled_saturated_nodes=2, peak_pair_accum_abs=45000,
        )
        self.assertIsNotNone(hi_msg)
        self.assertIn("45000", hi_msg or "")

    def test_weight_pair_risk_and_end_to_end_reduce_range_if_ml_present(self) -> None:
        try:
            import numpy as np  # type: ignore[import-not-found]
            import onnx  # type: ignore[import-not-found]
            from onnx import TensorProto, helper, numpy_helper  # type: ignore[import-not-found]
            import onnxruntime  # noqa: F401  # type: ignore[import-not-found]
            from PIL import Image  # type: ignore[import-not-found]
        except Exception as exc:  # pragma: no cover
            self.skipTest(f"ML packages unavailable: {exc}")

        # 1) 数学边界：[-64, 64] 满载同号配对 (64+64)*255 = 32640 <= 32767，严格零风险
        safe_u8s7 = np.array([[64, 64, -64, -64]], dtype=np.int8)
        r_safe = qom.analyze_int8_weight_avx2_pair_risk(safe_u8s7)
        self.assertFalse(r_safe["exceeds_7bit"])
        self.assertEqual(r_safe["risky_pairs"], 0)
        self.assertEqual(r_safe["worst_same_sign_pair_abs_sum"], 128)

        # 2) 越界边界：[65, 64] -> 129*255=32895 > 32767；[-65, -64] -> -32895 < -32768；[127, -127] 异号不溢出
        mixed = np.array([[65, 64, -65, -64, 127, -127]], dtype=np.int8)
        r_mixed = qom.analyze_int8_weight_avx2_pair_risk(mixed)
        self.assertTrue(r_mixed["exceeds_7bit"])
        self.assertEqual(r_mixed["total_pairs"], 3)
        self.assertEqual(r_mixed["risky_pairs"], 2)
        self.assertEqual(r_mixed["worst_same_sign_pair_abs_sum"], 129)

        # 3) 奇数归约维补零安全：[100, 100, 127] -> 前一对溢出，尾项补 0 不溢出
        odd = np.array([[100, 100, 127]], dtype=np.int8)
        r_odd = qom.analyze_int8_weight_avx2_pair_risk(odd)
        self.assertEqual(r_odd["total_pairs"], 2)
        self.assertEqual(r_odd["risky_pairs"], 1)

        # 4) 端到端量化对比：reduce_range=False (U8S8) vs reduce_range=True (U8S7) + 采样饱和检出
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            rng = np.random.default_rng(7)
            # 构造同号高幅值 1x1 卷积层（确保量化后权值分布包含接近 +127/+127 的成对权重）
            w0 = np.full((4, 3, 1, 1), 0.5, dtype=np.float32)
            w1 = np.full((4, 4, 1, 1), 1.0, dtype=np.float32)
            w1[0, 0, 0, 0] = 1.0
            w1[0, 1, 0, 0] = 1.0
            w1[1, :, 0, 0] = -1.0
            w2 = rng.uniform(-0.2, 0.2, size=(4, 4, 1, 1)).astype(np.float32)

            graph = helper.make_graph(
                [
                    helper.make_node("Conv", ["input", "w0"], ["h0"], name="/stem/Conv"),
                    helper.make_node("Relu", ["h0"], ["h0_r"], name="/stem/Relu"),
                    helper.make_node("Conv", ["h0_r", "w1"], ["h1"], name="/mid/Conv"),
                    helper.make_node("Relu", ["h1"], ["h1_r"], name="/mid/Relu"),
                    helper.make_node("Conv", ["h1_r", "w2"], ["h2"], name="/head/Conv"),
                    helper.make_node("GlobalAveragePool", ["h2"], ["gap"], name="/head/GAP"),
                    helper.make_node("Flatten", ["gap"], ["logits"], name="/head/Flatten"),
                ],
                "toy_u8s8_sat",
                [helper.make_tensor_value_info("input", TensorProto.FLOAT, [1, 3, 96, 96])],
                [helper.make_tensor_value_info("logits", TensorProto.FLOAT, [1, 4])],
                initializer=[
                    numpy_helper.from_array(w0, name="w0"),
                    numpy_helper.from_array(w1, name="w1"),
                    numpy_helper.from_array(w2, name="w2"),
                ],
            )
            src_model_path = root / "reticle_cls.onnx"
            onnx.save(helper.make_model(graph, opset_imports=[helper.make_opsetid("", 13)]), str(src_model_path))

            img_dir = root / "imgs"
            img_dir.mkdir()
            calib_entries = []
            for i, val in enumerate((10, 128, 250, 255)):
                arr = np.full((144, 192, 3), val, dtype=np.uint8)
                p = img_dir / f"s_{i}.png"
                Image.fromarray(arr).save(p)
                calib_entries.append({"path": str(p), "cx": 96.0, "cy": 72.0, "ui_scale": 1.0})

            spec = qom.MODEL_SPECS["reticle_cls"]
            out_u8s8 = root / "out_u8s8.onnx"
            out_u8s7 = root / "out_u8s7.onnx"

            meta_u8s8 = qom.quantize_onnx_model(
                src_model_path,
                out_u8s8,
                spec,
                calib_entries=calib_entries,
                mode="qdq-u8s8",
                exclude_preset="head",
                reduce_range=False,
                preprocess_graph=False,
            )
            self.assertFalse(meta_u8s8["reduce_range"])
            sat_u8s8 = qom.inspect_avx2_u8s8_saturation_risk(
                out_u8s8,
                mode="qdq-u8s8",
                reduce_range=False,
                sample_entries=calib_entries,
                spec=spec,
            )
            self.assertTrue(sat_u8s8["applicable"])
            self.assertTrue(sat_u8s8["avx2_overflow_possible"])
            self.assertGreater(sat_u8s8["max_abs_weight"], 64)
            self.assertGreater(sat_u8s8["risky_pairs"], 0)
            self.assertEqual(sat_u8s8["risk_level"], "high")
            self.assertGreaterEqual(sat_u8s8["sampling"]["saturated_nodes_max"], 1)
            self.assertGreater(sat_u8s8["sampling"]["peak_pair_accum_abs"], 32767)
            self.assertTrue(sat_u8s8["warnings"])

            meta_u8s7 = qom.quantize_onnx_model(
                src_model_path,
                out_u8s7,
                spec,
                calib_entries=calib_entries,
                mode="qdq-u8s8",
                exclude_preset="head",
                reduce_range=True,
                preprocess_graph=False,
            )
            self.assertTrue(meta_u8s7["reduce_range"])
            sat_u8s7 = qom.inspect_avx2_u8s8_saturation_risk(
                out_u8s7,
                mode="qdq-u8s8",
                reduce_range=True,
                sample_entries=calib_entries,
                spec=spec,
            )
            self.assertTrue(sat_u8s7["applicable"])
            self.assertFalse(sat_u8s7["avx2_overflow_possible"])
            self.assertLessEqual(sat_u8s7["max_abs_weight"], 64)
            self.assertEqual(sat_u8s7["risky_pairs"], 0)
            self.assertEqual(sat_u8s7["risk_level"], "none")
            self.assertEqual(sat_u8s7["warnings"], [])

            # qdq-s8s8 检查返回不适用且无告警
            sat_s8s8 = qom.inspect_avx2_u8s8_saturation_risk(out_u8s8, mode="qdq-s8s8", reduce_range=False)
            self.assertFalse(sat_s8s8["applicable"])
            self.assertEqual(sat_s8s8["risk_level"], "none")
            self.assertEqual(sat_s8s8["warnings"], [])

            # CLI 端到端验证：stderr 发射 WARNING 且 stdout 报告包含 avx2_saturation_risk
            manifest = root / "calib_manifest.json"
            manifest.write_text(json.dumps({"samples": calib_entries}), encoding="utf-8")
            cli_out = root / "cli_u8s8.onnx"
            buf_out = io.StringIO()
            buf_err = io.StringIO()
            with contextlib.redirect_stdout(buf_out), contextlib.redirect_stderr(buf_err):
                rc = qom.main(
                    [
                        "--input", str(src_model_path),
                        "--output", str(cli_out),
                        "--model-id", "reticle_cls",
                        "--exclude-preset", "head",
                        "--no-preprocess",
                        "--benchmark-runs", "0",
                        "--calib-manifest", str(manifest),
                    ]
                )
            self.assertEqual(rc, 0)
            self.assertIn("WARNING:", buf_err.getvalue())
            report = json.loads(buf_out.getvalue())
            self.assertEqual(report["avx2_saturation_risk"]["risk_level"], "high")
            self.assertFalse(report["quantization"]["reduce_range"])


if __name__ == "__main__":
    unittest.main()
