#!/usr/bin/env python3
"""纯标准库单元测试：覆盖 scripts/quantize_fish_det.py 的几何、解码、尾层识别、一致率与 CLI 契约。"""

from __future__ import annotations

import contextlib
import io
import json
import math
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

SCRIPTS_DIR = Path(__file__).resolve().parent
if str(SCRIPTS_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPTS_DIR))

import quantize_fish_det as qfd  # noqa: E402


def _build_synthetic_yolov8_nodes() -> tuple[list[qfd.NodeSpec], list[str], list[str]]:
    """构造与 YOLOv8n Detect 头同构但改名（model.99）的轻量图，验证非硬编码拓扑回溯。"""
    nodes = [
        qfd.NodeSpec("/model.0/conv/Conv", "Conv", ("images", "w0"), ("t0",), (16, 3, 3, 3)),
        qfd.NodeSpec("/model.0/act/Sigmoid", "Sigmoid", ("t0",), ("t0_sig",)),
        qfd.NodeSpec("/model.0/act/Mul", "Mul", ("t0", "t0_sig"), ("t0_out",)),
        qfd.NodeSpec("/model.1/conv/Conv", "Conv", ("t0_out", "w1"), ("t1_c",), (32, 16, 3, 3)),
        qfd.NodeSpec("/model.2/cv1/conv/Conv", "Conv", ("t1_c", "w2"), ("t2_c",), (32, 32, 1, 1)),
        qfd.NodeSpec("/model.3/conv/Conv", "Conv", ("t2_c", "w3"), ("t1",), (64, 32, 3, 3)),
        qfd.NodeSpec("/model.99/cv2.0/cv2.0.0/conv/Conv", "Conv", ("t1", "w_h0"), ("h20",), (64, 64, 3, 3)),
        qfd.NodeSpec("/model.99/cv3.0/cv3.0.0/conv/Conv", "Conv", ("t1", "w_h1"), ("h30",), (80, 64, 3, 3)),
        qfd.NodeSpec("/model.99/cv3.1/cv3.1.0/conv/Conv", "Conv", ("t1", "w_h2"), ("h31",), (80, 64, 3, 3)),
        qfd.NodeSpec("/model.99/cv2.0/cv2.0.2/Conv", "Conv", ("h20", "w_box0"), ("box0",), (64, 64, 1, 1)),
        qfd.NodeSpec("/model.99/cv3.0/cv3.0.2/Conv", "Conv", ("h30", "w_cls0"), ("cls0",), (2, 80, 1, 1)),
        qfd.NodeSpec("/model.99/cv3.1/cv3.1.2/Conv", "Conv", ("h31", "w_cls1"), ("cls1",), (2, 80, 1, 1)),
        qfd.NodeSpec("/model.99/Reshape_0", "Reshape", ("box0", "c_sh0"), ("r_box0",)),
        qfd.NodeSpec("/model.99/Reshape_3", "Reshape", ("cls0", "c_sh3"), ("r_cls0",)),
        qfd.NodeSpec("/model.99/Reshape_4", "Reshape", ("cls1", "c_sh4"), ("r_cls1",)),
        qfd.NodeSpec("/model.99/Concat", "Concat", ("r_box0",), ("cat_box",)),
        qfd.NodeSpec("/model.99/Concat_1", "Concat", ("r_cls0", "r_cls1"), ("cat_cls",)),
        qfd.NodeSpec("/model.99/Sigmoid", "Sigmoid", ("cat_cls",), ("cls_prob",)),
        qfd.NodeSpec("/model.99/proj/Reshape", "Reshape", ("cat_box", "c_dfl0"), ("dfl_r",)),
        qfd.NodeSpec("/model.99/proj/Transpose", "Transpose", ("dfl_r",), ("dfl_t0",)),
        qfd.NodeSpec("/model.99/proj/Softmax", "Softmax", ("dfl_t0",), ("dfl_sm",)),
        qfd.NodeSpec("/model.99/proj/Transpose_1", "Transpose", ("dfl_sm",), ("dfl_t1",)),
        # 故意不含 "dfl" 字样，测试基于权重形状 (1, 16, 1, 1) 的结构识别。
        qfd.NodeSpec("/model.99/proj/expect_conv", "Conv", ("dfl_t1", "w_expect"), ("dfl_c",), (1, 16, 1, 1)),
        qfd.NodeSpec("/model.99/proj/Reshape_1", "Reshape", ("dfl_c", "c_dfl1"), ("dfl_out",)),
        qfd.NodeSpec("/model.99/Slice", "Slice", ("dfl_out",), ("lt",)),
        qfd.NodeSpec("/model.99/Slice_1", "Slice", ("dfl_out",), ("rb",)),
        qfd.NodeSpec("/model.99/Sub", "Sub", ("anchors", "lt"), ("x1y1",)),
        qfd.NodeSpec("/model.99/Add_1", "Add", ("anchors", "rb"), ("x2y2",)),
        qfd.NodeSpec("/model.99/Add_2", "Add", ("x1y1", "x2y2"), ("sum_xy",)),
        qfd.NodeSpec("/model.99/Sub_1", "Sub", ("x2y2", "x1y1"), ("wh",)),
        qfd.NodeSpec("/model.99/Div_1", "Div", ("sum_xy", "two"), ("xy",)),
        qfd.NodeSpec("/model.99/Concat_2", "Concat", ("xy", "wh"), ("xywh",)),
        qfd.NodeSpec("/model.99/Mul_2", "Mul", ("xywh", "strides"), ("xywh_px",)),
        qfd.NodeSpec("/model.99/Concat_3", "Concat", ("xywh_px", "cls_prob"), ("output0",)),
    ]
    return nodes, ["output0"], ["images"]


class PureStdlibImportAndCliTests(unittest.TestCase):
    def test_import_does_not_pull_heavy_ml_packages(self) -> None:
        code = (
            "import sys; sys.path.insert(0, r'" + str(SCRIPTS_DIR) + "'); "
            "import quantize_fish_det; "
            "loaded = [m for m in ('onnx', 'onnxruntime', 'numpy', 'PIL') if m in sys.modules]; "
            "assert not loaded, f'unexpected eager imports: {loaded}'"
        )
        proc = subprocess.run([sys.executable, "-c", code], capture_output=True, text=True, check=False)
        self.assertEqual(proc.returncode, 0, msg=proc.stderr)

    def test_cli_help_and_dry_run(self) -> None:
        proc_help = subprocess.run(
            [sys.executable, str(SCRIPTS_DIR / "quantize_fish_det.py"), "--help"],
            capture_output=True,
            text=True,
            check=False,
        )
        self.assertEqual(proc_help.returncode, 0, msg=proc_help.stderr)
        self.assertIn("--calib-dir", proc_help.stdout)
        self.assertIn("--max-calib", proc_help.stdout)
        self.assertIn("--eval-dir", proc_help.stdout)
        self.assertIn("--benchmark-runs", proc_help.stdout)
        self.assertIn("--dry-run", proc_help.stdout)

        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            calib_dir = root / "calib"
            eval_dir = root / "eval"
            calib_dir.mkdir()
            eval_dir.mkdir()
            for i in range(10):
                (calib_dir / f"c_{i:02d}.png").write_bytes(b"png")
            for i in range(4):
                (eval_dir / f"e_{i:02d}.png").write_bytes(b"png")
            fake_model = root / "fake.onnx"
            fake_model.write_bytes(b"0123456789abcdef" * 16)
            report_json = root / "plan.json"

            buf = io.StringIO()
            with contextlib.redirect_stdout(buf):
                rc = qfd.main(
                    [
                        "--input",
                        str(fake_model),
                        "--output",
                        str(root / "out.onnx"),
                        "--calib-dir",
                        str(calib_dir),
                        "--max-calib",
                        "6",
                        "--eval-dir",
                        str(eval_dir),
                        "--benchmark-runs",
                        "12",
                        "--threads",
                        "1,2,4",
                        "--report-json",
                        str(report_json),
                        "--dry-run",
                    ]
                )
            self.assertEqual(rc, 0)
            payload = json.loads(buf.getvalue())
            self.assertTrue(payload["dry_run"])
            self.assertTrue(payload["input_exists"])
            self.assertEqual(payload["calib_selected_count"], 6)
            self.assertEqual(payload["eval_selected_count"], 4)
            self.assertEqual(payload["threads"], [1, 2, 4])
            self.assertEqual(payload["benchmark_runs"], 12)
            self.assertIn("input_size", payload)
            self.assertTrue(report_json.is_file())
            self.assertEqual(json.loads(report_json.read_text(encoding="utf-8"))["calib_selected_count"], 6)


class LetterboxAndDecodeParityTests(unittest.TestCase):
    def test_letterbox_meta_matches_cpp_coastal_ai(self) -> None:
        m720 = qfd.compute_letterbox_meta(1280, 720)
        self.assertAlmostEqual(m720.scale, 0.5, places=12)
        self.assertEqual((m720.resized_w, m720.resized_h, m720.pad_x, m720.pad_y), (640, 360, 0, 12))

        m1080 = qfd.compute_letterbox_meta(1920, 1080)
        self.assertAlmostEqual(m1080.scale, 1.0 / 3.0, places=12)
        self.assertEqual((m1080.resized_w, m1080.resized_h, m1080.pad_x, m1080.pad_y), (640, 360, 0, 12))

        # 20:9 宽屏 (2400x1080): scale = 640/2400 = 0.2666..., nh = lround(288) = 288, pad_y = 48
        m_wide = qfd.compute_letterbox_meta(2400, 1080)
        self.assertEqual((m_wide.resized_w, m_wide.resized_h, m_wide.pad_x, m_wide.pad_y), (640, 288, 0, 48))

        # 竖屏 / 方形：按高度受限，左右留边
        m_sq = qfd.compute_letterbox_meta(768, 768)
        self.assertAlmostEqual(m_sq.scale, 0.5, places=12)
        self.assertEqual((m_sq.resized_w, m_sq.resized_h, m_sq.pad_x, m_sq.pad_y), (384, 384, 128, 0))

        with self.assertRaises(ValueError):
            qfd.compute_letterbox_meta(0, 720)

    def test_decode_and_nms_matches_cpp_reference_and_transpose(self) -> None:
        meta = qfd.compute_letterbox_meta(1280, 720)
        # 5 个锚点：0=高置信普通鱼，1=重叠普通鱼(应被 NMS 抑制)，2=同位置金鱼(跨类不抑制)，
        # 3=左上角越界裁剪普通鱼，4=低于阈值/NaN 应丢弃
        anchors = [
            (320.0, 200.0, 40.0, 30.0, 0.85, 0.05),
            (322.0, 201.0, 40.0, 30.0, 0.55, 0.02),
            (320.0, 200.0, 36.0, 28.0, 0.10, 0.70),
            (5.0, 15.0, 30.0, 28.0, 0.30, 0.01),
            (100.0, 100.0, 20.0, 20.0, float("nan"), 0.20),
        ]
        # [1, 6, N]
        cf = [[[a[attr] for a in anchors] for attr in range(6)]]
        dets = qfd.decode_fish_output(cf, meta, conf_fish=0.20, conf_gold=0.26, nms_iou=0.45)
        self.assertEqual(len(dets), 3)
        self.assertEqual(dets[0].class_id, 0)
        self.assertFalse(dets[0].is_gold)
        self.assertAlmostEqual(dets[0].score, 0.85, places=6)
        self.assertAlmostEqual(dets[0].x1, 600.0, places=5)
        self.assertAlmostEqual(dets[0].y1, 346.0, places=5)
        self.assertAlmostEqual(dets[0].x2, 680.0, places=5)
        self.assertAlmostEqual(dets[0].y2, 406.0, places=5)

        self.assertEqual(dets[1].class_id, 1)
        self.assertTrue(dets[1].is_gold)
        self.assertAlmostEqual(dets[1].score, 0.70, places=6)

        self.assertEqual(dets[2].class_id, 0)
        self.assertAlmostEqual(dets[2].x1, 0.0, places=6)
        self.assertAlmostEqual(dets[2].y1, 0.0, places=6)
        self.assertAlmostEqual(dets[2].x2, 40.0, places=5)
        self.assertAlmostEqual(dets[2].y2, 34.0, places=5)

        # [1, N, 6] 转置布局应产出完全一致的结果
        cl = [[list(a) for a in anchors]]
        dets_t = qfd.decode_fish_output(cl, meta, conf_fish=0.20, conf_gold=0.26, nms_iou=0.45)
        self.assertEqual(dets_t, dets)

    def test_exact_bilinear_and_bgr_letterbox_if_numpy_present(self) -> None:
        try:
            import numpy as np  # type: ignore[import-not-found]
        except ImportError:
            self.skipTest("numpy not installed in pure-stdlib test env")

        # 构造 4x2 BGR 图像：B=10, G=100, R=200，验证 BGR->RGB 交换、114/255 留边与精确 lround。
        bgr = np.zeros((720, 1280, 3), dtype=np.uint8)
        bgr[:, :, 0] = 10
        bgr[:, :, 1] = 100
        bgr[:, :, 2] = 200
        tensor, meta = qfd.preprocess_letterbox_image(bgr, is_bgr=True)
        self.assertEqual(tensor.shape, (1, 3, 384, 640))
        self.assertEqual(tensor.dtype, np.float32)
        self.assertEqual(meta.pad_y, 12)
        pad_expected = np.float32(114.0) * (np.float32(1.0) / np.float32(255.0))
        self.assertAlmostEqual(float(tensor[0, 0, 0, 0]), float(pad_expected), places=6)
        self.assertAlmostEqual(float(tensor[0, 0, 12, 0]), float(np.float32(200.0) / np.float32(255.0)), places=6)
        self.assertAlmostEqual(float(tensor[0, 1, 12, 0]), float(np.float32(100.0) / np.float32(255.0)), places=6)
        self.assertAlmostEqual(float(tensor[0, 2, 12, 0]), float(np.float32(10.0) / np.float32(255.0)), places=6)


class TailExclusionAndParityTests(unittest.TestCase):
    def test_yolov8_tail_and_head_exclusion_presets(self) -> None:
        nodes, outs, ins = _build_synthetic_yolov8_nodes()

        tail_res = qfd.identify_yolov8_exclude_nodes(nodes, outs, ins, preset="tail")
        self.assertIn("/model.99/proj/expect_conv", tail_res["exclude_nodes"])
        self.assertIn("/model.99/Sigmoid", tail_res["exclude_nodes"])
        self.assertIn("/model.99/Concat_3", tail_res["exclude_nodes"])
        self.assertIn("/model.99/Mul_2", tail_res["exclude_nodes"])
        self.assertIn("/model.99/Div_1", tail_res["exclude_nodes"])
        self.assertNotIn("/model.99/cv2.0/cv2.0.2/Conv", tail_res["exclude_nodes"])
        self.assertNotIn("/model.0/conv/Conv", tail_res["exclude_nodes"])

        ht_res = qfd.identify_yolov8_exclude_nodes(nodes, outs, ins, preset="head-tail")
        self.assertIn("/model.99/cv2.0/cv2.0.2/Conv", ht_res["exclude_nodes"])
        self.assertIn("/model.99/cv3.0/cv3.0.2/Conv", ht_res["exclude_nodes"])
        self.assertNotIn("/model.99/cv2.0/cv2.0.0/conv/Conv", ht_res["exclude_nodes"])

        sht_res = qfd.identify_yolov8_exclude_nodes(
            nodes, outs, ins, preset="stem-head-tail", extra_exclude=["/model.99/cv2.0/cv2.0.0/conv/Conv"]
        )
        self.assertIn("/model.0/conv/Conv", sht_res["exclude_nodes"])
        self.assertIn("/model.99/cv2.0/cv2.0.0/conv/Conv", sht_res["exclude_nodes"])

        early_res = qfd.identify_yolov8_exclude_nodes(nodes, outs, ins, preset="early-head-tail")
        self.assertIn("/model.0/conv/Conv", early_res["exclude_nodes"])
        self.assertIn("/model.1/conv/Conv", early_res["exclude_nodes"])
        self.assertIn("/model.2/cv1/conv/Conv", early_res["exclude_nodes"])
        self.assertNotIn("/model.3/conv/Conv", early_res["exclude_nodes"])
        self.assertNotIn("/model.99/cv3.0/cv3.0.0/conv/Conv", early_res["exclude_nodes"])

        opt_res = qfd.identify_yolov8_exclude_nodes(nodes, outs, ins, preset="early-p3cls-head-tail")
        self.assertIn("/model.0/conv/Conv", opt_res["exclude_nodes"])
        self.assertIn("/model.2/cv1/conv/Conv", opt_res["exclude_nodes"])
        self.assertIn("/model.99/cv3.0/cv3.0.0/conv/Conv", opt_res["exclude_nodes"])
        self.assertNotIn("/model.99/cv3.1/cv3.1.0/conv/Conv", opt_res["exclude_nodes"])
        self.assertNotIn("/model.99/cv2.0/cv2.0.0/conv/Conv", opt_res["exclude_nodes"])

        full_res = qfd.identify_yolov8_exclude_nodes(nodes, outs, ins, preset="head-full-tail")
        self.assertIn("/model.99/cv2.0/cv2.0.0/conv/Conv", full_res["exclude_nodes"])
        self.assertIn("/model.99/cv3.0/cv3.0.0/conv/Conv", full_res["exclude_nodes"])
        self.assertNotIn("/model.0/conv/Conv", full_res["exclude_nodes"])

        none_res = qfd.identify_yolov8_exclude_nodes(nodes, outs, ins, preset="none")
        self.assertEqual(none_res["exclude_nodes"], [])

    def test_detection_parity_metrics(self) -> None:
        b_fish = qfd.FishDetBox(100.0, 200.0, 160.0, 240.0, 0.80, 0, False)
        b_gold = qfd.FishDetBox(400.0, 200.0, 460.0, 240.0, 0.72, 1, True)
        b_fish_q = qfd.FishDetBox(103.0, 204.0, 163.0, 244.0, 0.77, 0, False)
        b_gold_flip = qfd.FishDetBox(400.0, 200.0, 460.0, 240.0, 0.68, 0, False)
        b_extra = qfd.FishDetBox(10.0, 10.0, 30.0, 30.0, 0.25, 0, False)

        summary = qfd.evaluate_detection_parity(
            ref_per_frame=[[b_fish, b_gold], []],
            cand_per_frame=[[b_fish_q, b_gold_flip], [b_extra]],
            match_iou=0.50,
            frame_scales_to_720=[1.0, 1.0],
        )
        self.assertEqual(summary["ref_total_boxes"], 2)
        self.assertEqual(summary["cand_total_boxes"], 3)
        self.assertEqual(summary["matched_any_class"], 2)
        self.assertEqual(summary["matched_same_class"], 1)
        self.assertAlmostEqual(summary["detection_agreement_rate"], 0.5, places=6)
        self.assertEqual(summary["gold_ref_total"], 1)
        self.assertEqual(summary["gold_matched_any_class"], 1)
        self.assertEqual(summary["gold_matched_same_class"], 0)
        self.assertAlmostEqual(summary["gold_class_agreement"], 0.0, places=6)
        self.assertEqual(summary["extra_fp_total"], 1)
        self.assertEqual(summary["extra_fp_on_empty_frames"], 1)
        # 框 1 中心偏移 hypot(3, 4) = 5.0，框 2 中心偏移 0.0 -> 均值 2.5
        self.assertAlmostEqual(summary["center_offset_mean_px"], 2.5, places=4)
        self.assertAlmostEqual(summary["score_shift_mean_signed"], -0.035, places=6)
        self.assertAlmostEqual(summary["score_shift_mean_abs"], 0.035, places=6)

    def test_collect_image_paths_list_and_dir_sampling(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            imgs = root / "imgs"
            imgs.mkdir()
            for i in range(25):
                (imgs / f"f_{i:02d}.png").write_bytes(b"x")
            sampled = qfd.collect_image_paths(imgs, max_count=8, seed=42)
            self.assertEqual(len(sampled), 8)
            self.assertEqual(sampled, sorted(sampled))
            # 同 seed 可复现
            self.assertEqual(sampled, qfd.collect_image_paths(imgs, max_count=8, seed=42))

            lst = root / "list.txt"
            lst.write_text("# comment\nimgs/f_00.png\nimgs/f_10.png\n", encoding="utf-8")
            listed = qfd.collect_image_paths(None, list_file=lst)
            self.assertEqual([p.name for p in listed], ["f_00.png", "f_10.png"])

            raw_sz, zip_sz = qfd.measure_zip_deflate_size(lst)
            self.assertGreater(raw_sz, 0)
            self.assertGreater(zip_sz, 0)


if __name__ == "__main__":
    unittest.main(verbosity=2)
