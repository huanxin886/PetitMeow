#!/usr/bin/env python3
"""纯标准库单元测试：覆盖 scripts/eval_fish_det_lut.py 的 LUT 生成、死区直通、增益限幅、
目录正负样本发现、指标汇总、Markdown 表格、参数扫参、CLI --help 与懒加载契约。

若运行环境已安装 numpy，额外验证融合查表张量与 Baseline 张量在死区一致及暗帧提亮行为。
"""

from __future__ import annotations

from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

SCRIPTS_DIR = Path(__file__).resolve().parent
if str(SCRIPTS_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPTS_DIR))

import eval_fish_det_lut as mod  # noqa: E402
import quantize_fish_det as qfd  # noqa: E402


class TestLutAlgorithm(unittest.TestCase):
    def test_deadzone_identity_bypass(self) -> None:
        res = mod.build_lut_from_rgb_means(150.0, 150.0, 150.0)
        self.assertTrue(res.is_identity)
        self.assertAlmostEqual(res.gamma, 1.0, places=6)
        self.assertEqual(res.gains, (1.0, 1.0, 1.0))
        self.assertEqual(len(res.lut), 3)
        for c in range(3):
            self.assertEqual(len(res.lut[c]), 256)
            self.assertAlmostEqual(res.lut[c][0], 0.0, places=6)
            self.assertAlmostEqual(res.lut[c][128], 128.0 / 255.0, places=6)
            self.assertAlmostEqual(res.lut[c][255], 1.0, places=6)

    def test_wb_deadzone_boundary_stays_identity(self) -> None:
        # mean = (145, 150, 155) -> gray = 150, max_wb_dev ~ 0.0345 <= 0.08, luma ~ 0.587 >= 0.36
        res = mod.build_lut_from_rgb_means(145.0, 150.0, 155.0)
        self.assertTrue(res.is_identity)
        self.assertEqual(res.gains, (1.0, 1.0, 1.0))
        self.assertAlmostEqual(res.gamma, 1.0, places=6)

    def test_gain_clamping_on_strong_color_cast(self) -> None:
        # mean = (240, 100, 50) -> gray = 130
        # raw_r = 0.5417 -> clamp gain_min(0.75); raw_g = 1.30; raw_b = 2.60 -> clamp gain_max(1.35)
        cfg = mod.FishDetLutConfig()
        res = mod.build_lut_from_rgb_means(240.0, 100.0, 50.0, cfg)
        self.assertFalse(res.is_identity)
        self.assertAlmostEqual(res.gains[0], cfg.gain_min, places=6)
        self.assertAlmostEqual(res.gains[1], 1.30, places=6)
        self.assertAlmostEqual(res.gains[2], cfg.gain_max, places=6)
        self.assertAlmostEqual(res.gamma, 1.0, places=6)
        self.assertAlmostEqual(res.lut[0][200], (200.0 / 255.0) * cfg.gain_min, places=6)
        self.assertAlmostEqual(res.lut[2][255], 1.0, places=6)

    def test_dark_frame_gamma_boost_and_floor(self) -> None:
        cfg = mod.FishDetLutConfig(
            dark_luma_threshold=0.36,
            dark_luma_floor=0.10,
            gamma_min=0.72,
        )
        # luma = 0.23 -> t = 0.5 -> gamma = 0.86
        v_mid = 0.23 * 255.0
        res_mid = mod.build_lut_from_rgb_means(v_mid, v_mid, v_mid, cfg)
        self.assertFalse(res_mid.is_identity)
        self.assertEqual(res_mid.gains, (1.0, 1.0, 1.0))
        self.assertAlmostEqual(res_mid.gamma, 0.86, places=5)
        self.assertAlmostEqual(res_mid.lut[0][128], (128.0 / 255.0) ** res_mid.gamma, places=6)
        self.assertGreater(res_mid.lut[0][128], 128.0 / 255.0)

        # mean = (0, 0, 0) -> luma = 0 <= floor -> gamma = gamma_min, raw_c = 0 -> gain_min
        res_black = mod.build_lut_from_rgb_means(0.0, 0.0, 0.0, cfg)
        self.assertFalse(res_black.is_identity)
        self.assertAlmostEqual(res_black.gamma, cfg.gamma_min, places=6)
        self.assertEqual(res_black.gains, (cfg.gain_min, cfg.gain_min, cfg.gain_min))


class TestLetterboxDecodeAndSweepConfig(unittest.TestCase):
    def test_letterbox_and_strict_nms_parity(self) -> None:
        meta = qfd.compute_letterbox_meta(1280, 720)
        self.assertAlmostEqual(meta.scale, 0.5, places=6)
        self.assertEqual((meta.resized_w, meta.resized_h, meta.pad_x, meta.pad_y), (640, 360, 0, 12))

        # 精确构造 IoU == 0.45 的两个同类框：严格 iou > 0.45 抑制，故两者均应保留
        overlap = 0.90 / 1.45
        shift = 1.0 - overlap
        b1 = qfd.FishDetBox(0.0, 0.0, 1.0, 1.0, 0.9, 0, False)
        b2 = qfd.FishDetBox(shift, 0.0, shift + 1.0, 1.0, 0.8, 0, False)
        self.assertAlmostEqual(qfd.compute_box_iou(b1, b2), 0.45, places=12)
        self.assertEqual(len(qfd.nms_per_class([b1, b2], nms_iou=0.45)), 2)

        b3 = qfd.FishDetBox(shift - 1e-4, 0.0, shift + 1.0 - 1e-4, 1.0, 0.8, 0, False)
        self.assertEqual(len(qfd.nms_per_class([b1, b3], nms_iou=0.45)), 1)

    def test_build_sweep_configs_cartesian(self) -> None:
        combos = mod.build_sweep_configs(
            mod.FishDetLutConfig(),
            sweep_gain_max=[1.25, 1.35],
            sweep_dark_threshold=[0.30, 0.36, 0.42],
        )
        self.assertEqual(len(combos), 6)
        self.assertEqual(combos[0][0], {"gain_max": 1.25, "dark_luma_threshold": 0.30})
        self.assertAlmostEqual(combos[-1][1].gain_max, 1.35)
        self.assertAlmostEqual(combos[-1][1].dark_luma_threshold, 0.42)


class TestDatasetDiscovery(unittest.TestCase):
    def _touch(self, path: Path) -> None:
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(b"\x89PNG\r\n\x1a\n")

    def test_canonical_four_periods_with_mixed_layouts(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            self._touch(root / "day" / "positive" / "a.png")
            self._touch(root / "day" / "negative" / "b.png")
            self._touch(root / "morning" / "pos" / "c.jpg")
            self._touch(root / "morning" / "nofish" / "d.jpg")
            self._touch(root / "dusk" / "fish" / "e.png")
            self._touch(root / "dusk" / "empty" / "f.png")
            self._touch(root / "night" / "shot_01.png")
            self._touch(root / "night" / "shot_02_water_only.png")
            self._touch(root / "night" / "shot_03_nofish.png")
            self._touch(root / "night" / "notes.txt")

            samples, groups = mod.discover_dataset(root, default_label="pos")
            self.assertEqual(groups, ["day", "morning", "dusk", "night"])
            self.assertEqual(len(samples), 9)

            by_name = {s.path.name: (s.group, s.is_positive) for s in samples}
            self.assertEqual(by_name["a.png"], ("day", True))
            self.assertEqual(by_name["b.png"], ("day", False))
            self.assertEqual(by_name["c.jpg"], ("morning", True))
            self.assertEqual(by_name["d.jpg"], ("morning", False))
            self.assertEqual(by_name["e.png"], ("dusk", True))
            self.assertEqual(by_name["f.png"], ("dusk", False))
            self.assertEqual(by_name["shot_01.png"], ("night", True))
            self.assertEqual(by_name["shot_02_water_only.png"], ("night", False))
            self.assertEqual(by_name["shot_03_nofish.png"], ("night", False))

    def test_custom_subdirs_and_default_label_neg(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            self._touch(root / "20261206" / "verify_fail_01.jpg")
            self._touch(root / "20261206" / "nofish30_01.jpg")
            self._touch(root / "20261207" / "frame_positive.jpg")

            samples, groups = mod.discover_dataset(root, default_label="neg")
            self.assertEqual(groups, ["20261206", "20261207"])
            by_name = {s.path.name: (s.group, s.is_positive) for s in samples}
            self.assertEqual(by_name["verify_fail_01.jpg"], ("20261206", False))
            self.assertEqual(by_name["nofish30_01.jpg"], ("20261206", False))
            self.assertEqual(by_name["frame_positive.jpg"], ("20261207", True))

    def test_flat_root_directory(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            self._touch(root / "img_1.png")
            self._touch(root / "img_2_neg.png")
            samples, groups = mod.discover_dataset(root, default_label="pos")
            self.assertEqual(groups, [root.name])
            self.assertEqual([s.is_positive for s in samples], [True, False])


class TestMetricsAndFormatting(unittest.TestCase):
    def test_aggregation_and_markdown_tables(self) -> None:
        base_records = [
            mod.FrameEvalRecord("a.png", "day", True, 1, 1, 0, (0.60,), 1.0, 9.0, 10.0, False),
            mod.FrameEvalRecord("b.png", "day", False, 1, 1, 0, (0.30,), 1.0, 9.0, 10.0, False),
            mod.FrameEvalRecord("c.png", "night", True, 0, 0, 0, (), 1.0, 9.0, 10.0, False),
            mod.FrameEvalRecord("d.png", "night", False, 0, 0, 0, (), 1.0, 9.0, 10.0, False),
        ]
        lut_records = [
            mod.FrameEvalRecord("a.png", "day", True, 1, 1, 0, (0.62,), 1.2, 9.0, 10.2, False),
            mod.FrameEvalRecord("b.png", "day", False, 0, 0, 0, (), 1.2, 9.0, 10.2, False),
            mod.FrameEvalRecord("c.png", "night", True, 2, 1, 1, (0.40, 0.50), 1.4, 9.0, 10.4, True),
            mod.FrameEvalRecord("d.png", "night", False, 0, 0, 0, (), 1.4, 9.0, 10.4, True),
        ]
        comps = mod.build_group_comparisons(base_records, lut_records, ["day", "night"])
        self.assertEqual([c.group for c in comps], ["day", "night", "ALL"])

        all_comp = comps[-1]
        self.assertEqual(all_comp.baseline.pos_det_count, 1)
        self.assertEqual(all_comp.lut.pos_det_count, 3)
        self.assertEqual(all_comp.delta_pos_det, 2)
        self.assertAlmostEqual(all_comp.baseline.neg_fp_rate, 0.5, places=6)
        self.assertAlmostEqual(all_comp.lut.neg_fp_rate, 0.0, places=6)
        self.assertAlmostEqual(all_comp.delta_neg_fp_rate, -0.5, places=6)
        self.assertAlmostEqual(all_comp.lut.lut_trigger_rate, 0.5, places=6)

        md = mod.format_comparison_markdown(comps)
        self.assertIn("| Group |", md)
        self.assertIn("| day |", md)
        self.assertIn("| night |", md)
        self.assertIn("| **ALL** |", md)

        sweep_md = mod.format_sweep_markdown(
            [
                mod.SweepEntry(
                    params={"gain_max": 1.35, "dark_luma_threshold": 0.36},
                    config=mod.FishDetLutConfig(),
                    all_comparison=all_comp,
                    group_comparisons=tuple(comps),
                )
            ]
        )
        self.assertIn("gain_max", sweep_md)
        self.assertIn("dark_luma_threshold", sweep_md)
        self.assertIn("1.350", sweep_md)


class TestCliAndLazyImports(unittest.TestCase):
    def test_cli_help_runs_cleanly(self) -> None:
        proc = subprocess.run(
            [sys.executable, str(SCRIPTS_DIR / "eval_fish_det_lut.py"), "--help"],
            capture_output=True,
            text=True,
            check=False,
        )
        self.assertEqual(proc.returncode, 0, msg=proc.stderr)
        self.assertIn("--dataset-dir", proc.stdout)
        self.assertIn("--sweep-gain-max", proc.stdout)
        self.assertIn("--sweep-dark-threshold", proc.stdout)

    def test_import_does_not_pull_ml_packages(self) -> None:
        code = (
            "import sys; sys.path.insert(0, r'" + str(SCRIPTS_DIR) + "'); "
            "import eval_fish_det_lut; "
            "loaded = [m for m in ('onnx', 'onnxruntime', 'numpy', 'PIL') if m in sys.modules]; "
            "assert not loaded, f'unexpected eager imports: {loaded}'"
        )
        proc = subprocess.run([sys.executable, "-c", code], capture_output=True, text=True, check=False)
        self.assertEqual(proc.returncode, 0, msg=proc.stderr)


class TestOptionalNumpyPipeline(unittest.TestCase):
    def test_fused_lut_matches_raw_in_deadzone_and_boosts_dark_frame(self) -> None:
        try:
            import numpy as np  # type: ignore[import-not-found]
        except ImportError:
            self.skipTest("numpy not installed in this Python environment")

        bright = np.full((72, 128, 3), 160, dtype=np.uint8)
        raw_t, lb_raw = qfd.preprocess_letterbox_image(bright)
        lut_t, lb_lut, lut_res = mod.preprocess_letterbox_lut_image(bright, mod.FishDetLutConfig())
        self.assertEqual(lb_raw, lb_lut)
        self.assertTrue(lut_res.is_identity)
        self.assertEqual(raw_t.shape, (1, 3, mod.INPUT_H, mod.INPUT_W))
        self.assertTrue(np.allclose(raw_t, lut_t, atol=1e-6))

        dark = np.full((72, 128, 3), 40, dtype=np.uint8)
        raw_d, _ = qfd.preprocess_letterbox_image(dark)
        lut_d, lb_d, lut_res_d = mod.preprocess_letterbox_lut_image(dark, mod.FishDetLutConfig())
        self.assertFalse(lut_res_d.is_identity)
        self.assertLess(lut_res_d.gamma, 1.0)
        y0, y1 = lb_d.pad_y, lb_d.pad_y + lb_d.resized_h
        x0, x1 = lb_d.pad_x, lb_d.pad_x + lb_d.resized_w
        self.assertGreater(float(lut_d[0, 0, y0:y1, x0:x1].mean()), float(raw_d[0, 0, y0:y1, x0:x1].mean()))


if __name__ == "__main__":
    unittest.main()
