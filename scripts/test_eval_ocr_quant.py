#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""scripts/eval_ocr_quant.py 的纯标准库离线单元测试。"""

from __future__ import annotations

import contextlib
import io
import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

SCRIPTS_DIR = Path(__file__).resolve().parent
REPO_ROOT = SCRIPTS_DIR.parent
if str(SCRIPTS_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPTS_DIR))

import eval_ocr_quant as mod  # noqa: E402


class EvalOcrQuantTests(unittest.TestCase):
    """覆盖现役 OCR 资产核验、输出目录防护守门、CER/延迟统计与缺依赖友好报错。"""

    def test_hygiene_line_budget_and_zero_eager_ml_imports(self) -> None:
        script_path = SCRIPTS_DIR / "eval_ocr_quant.py"
        raw = script_path.read_bytes()
        self.assertFalse(raw.startswith(b"\xef\xbb\xbf"), "UTF-8 BOM detected in eval_ocr_quant.py")
        lines = raw.decode("utf-8").splitlines()
        self.assertLessEqual(len(lines), 440, f"eval_ocr_quant.py exceeded 440 lines: {len(lines)}")
        test_lines = Path(__file__).read_text(encoding="utf-8").splitlines()
        self.assertLessEqual(len(test_lines), 300, f"test_eval_ocr_quant.py exceeded 300 lines: {len(test_lines)}")

        code = (
            f"import sys; sys.path.insert(0, {str(SCRIPTS_DIR)!r}); "
            "import eval_ocr_quant; "
            "bad = [m for m in ('onnx', 'onnxruntime', 'numpy', 'PIL') if m in sys.modules]; "
            "assert not bad, f'unexpected eager imports: {bad}'"
        )
        proc = subprocess.run([sys.executable, "-c", code], capture_output=True, text=True, check=False)
        self.assertEqual(proc.returncode, 0, msg=proc.stderr)

    def test_dry_run_passes_on_repo_ocr_assets_and_detects_manifest_drift(self) -> None:
        buf = io.StringIO()
        with contextlib.redirect_stdout(buf):
            rc = mod.main(["--dry-run", "--format", "json"])
        self.assertEqual(rc, 0)
        payload = json.loads(buf.getvalue())
        dry = payload["dry_run"]
        self.assertTrue(dry["all_matched"], msg=dry)
        names = [item["name"] for item in dry["assets"]]
        self.assertEqual(names, ["det.onnx", "rec.onnx", "keys.txt"])
        self.assertIn("libfastdeploy_ppocr.so", dry["fastdeploy_constraint"])
        for item in dry["assets"]:
            self.assertTrue(item["exists"])
            self.assertTrue(item["matches_manifest"])
            self.assertGreater(item["raw_bytes"], 0)

        # 构造漂移 manifest，确认 --dry-run 返回非零并标出 size/sha256 不一致
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            ocr_dir = root / "ocr"
            ocr_dir.mkdir()
            (ocr_dir / "det.onnx").write_bytes(b"det-payload")
            (ocr_dir / "rec.onnx").write_bytes(b"rec-payload")
            (ocr_dir / "keys.txt").write_bytes(b"abc\n")
            fake_manifest = root / "manifest.json"
            fake_manifest.write_text(
                json.dumps(
                    {
                        "version": "0.0.0-test",
                        "models": [
                            {"path": "resource/model/ocr/det.onnx", "size": 999, "sha256": "0" * 64},
                            {"path": "resource/model/ocr/rec.onnx", "size": 11, "sha256": "1" * 64},
                            {"path": "resource/model/ocr/keys.txt", "size": 4, "sha256": "2" * 64},
                        ],
                    }
                ),
                encoding="utf-8",
            )
            out_buf = io.StringIO()
            with contextlib.redirect_stdout(out_buf):
                rc_bad = mod.main(
                    ["--dry-run", "--ocr-dir", str(ocr_dir), "--manifest", str(fake_manifest), "--format", "json"]
                )
            self.assertEqual(rc_bad, 1)
            bad_dry = json.loads(out_buf.getvalue())["dry_run"]
            self.assertFalse(bad_dry["all_matched"])
            self.assertIn("sha256_mismatch", bad_dry["assets"][0]["mismatch_reasons"])

    def test_guard_output_dir_rejects_active_ocr_paths_and_allows_isolated_dir(self) -> None:
        active_ocr = REPO_ROOT / "resource" / "resource" / "model" / "ocr"
        relative_ocr = Path("resource") / "resource" / "model" / "ocr"
        normalized_ocr = active_ocr.parent / "ocr" / "."
        traversing_ocr = active_ocr / ".." / "ocr"
        nested_ocr = active_ocr / "exp_int8"

        for forbidden in (active_ocr, normalized_ocr, traversing_ocr, nested_ocr):
            with self.subTest(path=str(forbidden)):
                with self.assertRaisesRegex(ValueError, "安全守门拦截"):
                    mod.guard_output_dir(forbidden, active_ocr)

        # CLI 在仓库根目录下传入相对路径与子目录时均须直接拒绝返回非零
        for rel_arg in (str(relative_ocr), "resource/resource/model/../model/ocr", str(nested_ocr)):
            with self.subTest(cli_out_dir=rel_arg):
                proc = subprocess.run(
                    [sys.executable, str(SCRIPTS_DIR / "eval_ocr_quant.py"), "--quantize", "--out-dir", rel_arg],
                    cwd=str(REPO_ROOT),
                    capture_output=True,
                    text=True,
                    encoding="utf-8",
                    errors="replace",
                    check=False,
                )
                self.assertEqual(proc.returncode, 2)
                self.assertIn("安全守门拦截", proc.stderr)

        with tempfile.TemporaryDirectory() as td:
            safe = mod.guard_output_dir(Path(td) / "ocr_int8_exp", active_ocr)
            self.assertTrue(safe.is_absolute())

    def test_guard_blocks_custom_ocr_bypass_resource_tree_case_and_report_paths(self) -> None:
        active_ocr = REPO_ROOT / "resource" / "resource" / "model" / "ocr"
        res_root = REPO_ROOT / "resource" / "resource"
        res_model_dir = res_root / "model"
        keys_path = active_ocr / "keys.txt"
        keys_sha_before = mod.sha256_file(keys_path)

        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            custom_ocr = root / "custom_ocr"
            custom_ocr.mkdir()

            # 1) 传入自定义 --ocr-dir 仍严禁覆写仓库现役 DEFAULT_OCR_DIR、打包资产树或祖先目录
            for forbidden in (
                active_ocr,
                active_ocr / "nested_exp",
                res_model_dir,
                res_root,
                REPO_ROOT / "resource",
                root,  # 自定义 ocr_dir 的祖先目录
                Path(str(active_ocr).upper()),
                Path(str(res_model_dir).upper()),
            ):
                with self.subTest(custom_ocr_forbidden=str(forbidden)):
                    with self.assertRaisesRegex(ValueError, "安全守门拦截"):
                        mod.guard_output_dir(forbidden, custom_ocr)

            # 自定义 --ocr-dir 搭配兄弟目录与独立报告子目录应放行
            sibling_out = mod.guard_output_dir(root / "exp_out", custom_ocr)
            self.assertEqual(sibling_out, (root / "exp_out").resolve())

            # 2) CLI 端到端：自定义 --ocr-dir 绕过、资产父目录与大小写变体均须返回 2
            cli_cases = [
                ["--quantize", "--ocr-dir", str(custom_ocr), "--out-dir", "resource/resource/model/ocr"],
                ["--quantize", "--out-dir", "resource/resource/model"],
                ["--quantize", "--out-dir", "RESOURCE/Resource/Model/OCR"],
                ["--dry-run", "--report-md", "resource/resource/model/ocr/keys.txt"],
                ["--dry-run", "--report-json", "resource/resource/model/ocr/report.json"],
                ["--dry-run", "--ocr-dir", str(custom_ocr), "--report-md", "RESOURCE/Resource/Model/report.md"],
                ["--dry-run", "--report-json", "resource/resource/model/report.json"],
            ]
            for argv in cli_cases:
                with self.subTest(cli_argv=argv):
                    proc = subprocess.run(
                        [sys.executable, str(SCRIPTS_DIR / "eval_ocr_quant.py"), *argv],
                        cwd=str(REPO_ROOT),
                        capture_output=True,
                        text=True,
                        encoding="utf-8",
                        errors="replace",
                        check=False,
                    )
                    self.assertEqual(proc.returncode, 2, msg=proc.stdout + proc.stderr)
                    self.assertIn("安全守门拦截", proc.stderr)

        # 确认现役 keys.txt 未被任何 --report-md 尝试触碰
        self.assertEqual(mod.sha256_file(keys_path), keys_sha_before)

    def test_cer_eval_metrics_percentiles_and_markdown_report(self) -> None:
        # 1) CER 边界与中文插删改
        self.assertEqual(mod.compute_cer("", ""), 0.0)
        self.assertEqual(mod.compute_cer("", "多字"), 1.0)
        self.assertEqual(mod.compute_cer("钓鱼", ""), 1.0)
        self.assertEqual(mod.compute_cer("心愿镇海钓", "心愿镇海钓"), 0.0)
        # 替换 1 字：5 字符中错 1 字 => 0.2
        self.assertAlmostEqual(mod.compute_cer("心愿镇海钓", "心愿镇河钓"), 0.2, places=6)
        # 插入 1 字：4 字符中编辑距离 1 => 0.25
        self.assertAlmostEqual(mod.compute_cer("体力不足", "体力值不足"), 0.25, places=6)
        # 删除 1 字：4 字符中编辑距离 1 => 0.25
        self.assertAlmostEqual(mod.compute_cer("收获成功", "收获成"), 0.25, places=6)

        # 2) 汇总指标与 p50/p95 延迟分位数
        records = [
            {"image": "a.png", "expected": "金币100", "predicted": "金币100", "latency_ms": 10.0},
            {"image": "b.png", "expected": "心愿镇海钓", "predicted": "心愿镇河钓", "latency_ms": 20.0},
            {"image": "c.png", "expected": "确认", "predicted": "确认", "latency_ms": 30.0},
            {"image": "d.png", "expected": "取消", "predicted": "取消掉", "latency_ms": 40.0},
            {"image": "e.png", "expected": "待预测样本", "latency_ms": 50.0},
        ]
        summary = mod.summarize_eval_records(records)
        self.assertEqual(summary["total_samples"], 5)
        self.assertEqual(summary["evaluated_samples"], 4)
        self.assertEqual(summary["unpredicted_samples"], 1)
        self.assertEqual(summary["exact_matches"], 2)
        self.assertAlmostEqual(summary["exact_match_rate"], 0.5, places=6)
        # total_edits = 0 + 1 + 0 + 1 = 2; total_ref_chars = 5 + 5 + 2 + 2 = 14
        self.assertEqual(summary["total_edit_distance"], 2)
        self.assertEqual(summary["total_ref_chars"], 14)
        self.assertAlmostEqual(summary["cer"], 2.0 / 14.0, places=5)
        self.assertEqual(summary["latency_ms"]["count"], 5)
        self.assertAlmostEqual(summary["latency_ms"]["p50"], 30.0, places=3)
        self.assertAlmostEqual(summary["latency_ms"]["p95"], 48.0, places=3)

        # 3) JSONL 加载 + CLI 产出 Markdown/JSON 报告
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            labels_p = root / "labels.jsonl"
            labels_p.write_text(
                "\n".join(json.dumps(r, ensure_ascii=False) for r in records) + "\n",
                encoding="utf-8",
            )
            md_out = root / "report.md"
            json_out = root / "report.json"
            out_buf = io.StringIO()
            with contextlib.redirect_stdout(out_buf):
                rc = mod.main(
                    [
                        "--dry-run",
                        "--eval-labels",
                        str(labels_p),
                        "--report-md",
                        str(md_out),
                        "--report-json",
                        str(json_out),
                    ]
                )
            self.assertEqual(rc, 0)
            md_text = md_out.read_text(encoding="utf-8")
            self.assertIn("PP-OCRv6 离线量化与基准评估报告", md_text)
            self.assertIn("字符错误率 CER", md_text)
            self.assertIn("延迟 p50 / p95", md_text)
            self.assertFalse(md_out.read_bytes().startswith(b"\xef\xbb\xbf"))
            self.assertEqual(json.loads(json_out.read_text(encoding="utf-8"))["eval_summary"]["exact_matches"], 2)

    def test_missing_ml_dependencies_returns_actionable_error_without_traceback(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            out_dir = Path(td) / "exp_out"
            err_buf = io.StringIO()
            with mock.patch.object(
                mod,
                "check_ocr_quant_dependencies",
                return_value={"onnx": False, "onnxruntime": False, "numpy": True},
            ):
                with contextlib.redirect_stderr(err_buf):
                    rc = mod.main(["--quantize", "--out-dir", str(out_dir)])
            self.assertEqual(rc, 2)
            stderr = err_buf.getvalue()
            self.assertIn("pip install onnx onnxruntime", stderr)
            self.assertNotIn("Traceback", stderr)
            self.assertNotIn("ImportError", stderr)

    def test_arm64_fastdeploy_risk_classifier(self) -> None:
        high = mod.classify_arm64_fastdeploy_risk({"DynamicQuantizeLinear": 12, "ConvInteger": 12, "Relu": 20})
        self.assertEqual(high["risk_level"], "high")
        self.assertEqual(high["dynamic_quantize_linear_ops"], 12)
        med = mod.classify_arm64_fastdeploy_risk({"QLinearConv": 8, "Relu": 8})
        self.assertEqual(med["risk_level"], "medium")
        low = mod.classify_arm64_fastdeploy_risk({"Conv": 10, "Relu": 10})
        self.assertEqual(low["risk_level"], "low")


if __name__ == "__main__":
    unittest.main(verbosity=2)
