#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""构建与开发脚本（build-agent.ps1 / fast-build.ps1 / dev-env.ps1）安全与变体隔离回归单测。"""
from __future__ import annotations

import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

SCRIPTS_DIR = Path(__file__).resolve().parent
if str(SCRIPTS_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPTS_DIR))

from test_build_interface_json import TestBuildInterfaceJson  # noqa: E402, F401
from test_eval_ocr_quant import EvalOcrQuantTests  # noqa: E402, F401
from test_sanitizer_gate import HostSanitizerGateTests  # noqa: E402, F401
from test_sign_manifest import SignManifestAndWorkflowGuardTests  # noqa: E402, F401
REPO_ROOT = SCRIPTS_DIR.parent
PWSH_BIN = shutil.which("pwsh")


def _write_agent_dist(
    root: Path,
    *,
    active_variant: str,
    abis_spec: dict[str, tuple[str, bytes]],
    write_manifest: bool = True,
) -> None:
    dist_dir = root / "agent-dist"
    abis_record: dict[str, dict[str, object]] = {}
    for abi, (variant, payload) in abis_spec.items():
        so_path = dist_dir / abi / "jniLibs" / "libpetit_agent.so"
        inproc_path = dist_dir / abi / "jniLibs" / "libpetit_agent_inproc.so"
        so_path.parent.mkdir(parents=True, exist_ok=True)
        so_path.write_bytes(payload)
        inproc_payload = b"INPROC_" + payload
        inproc_path.write_bytes(inproc_payload)
        abis_record[abi] = {
            "variant": variant,
            "sha256": hashlib.sha256(payload).hexdigest(),
            "size_bytes": len(payload),
            "inproc_sha256": hashlib.sha256(inproc_payload).hexdigest(),
            "inproc_size_bytes": len(inproc_payload),
        }
    if write_manifest:
        manifest = {
            "schema_version": 1,
            "active_variant": active_variant,
            "build_type": "Release",
            "petit_debug_package": active_variant == "debug",
            "abis": abis_record,
            "updated_at_utc": "2026-12-15T00:00:00Z",
        }
        (dist_dir / ".variant-manifest.json").write_text(
            json.dumps(manifest, indent=2) + "\n",
            encoding="utf-8",
            newline="\n",
        )


class ScriptHygieneStaticTests(unittest.TestCase):
    """不依赖 pwsh 的静态红线测试：确认无硬编码调试 Token 或个人绝对路径。"""

    def test_dev_and_build_scripts_contain_no_hardcoded_secrets_or_personal_paths(self) -> None:
        targets = [
            SCRIPTS_DIR / "dev-env.ps1",
            SCRIPTS_DIR / "record-round.ps1",
            SCRIPTS_DIR / "speed-run.ps1",
            SCRIPTS_DIR / "test-with-shots.ps1",
            SCRIPTS_DIR / "fast-build.ps1",
            SCRIPTS_DIR / "build-agent.ps1",
            SCRIPTS_DIR / "build-slim-apk.ps1",
            SCRIPTS_DIR / "verify-all-gates.ps1",
            SCRIPTS_DIR / "check_arch_gates.py",
            SCRIPTS_DIR / "check_pipeline_graph.py",
            SCRIPTS_DIR / "eval_ocr_quant.py",
            SCRIPTS_DIR / "sign_manifest.py",
        ]
        bearer_hex_re = re.compile(r"Bearer\s+[0-9a-fA-F]{16,}")
        for path in targets:
            with self.subTest(script=path.name):
                raw = path.read_bytes()
                self.assertFalse(raw.startswith(b"\xef\xbb\xbf"), f"UTF-8 BOM detected in {path.name}")
                text = raw.decode("utf-8")
                self.assertNotIn("mcxia", text)
                self.assertNotIn("C:\\Users\\", text)
                self.assertNotIn("D:\\Work\\", text)
                self.assertIsNone(bearer_hex_re.search(text))


    def test_check_arch_gates_passes_on_repo_and_rejects_broken_contract(self) -> None:
        import importlib.util

        spec = importlib.util.spec_from_file_location("check_arch_gates", SCRIPTS_DIR / "check_arch_gates.py")
        assert spec and spec.loader
        mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(mod)

        ok, errors, summary = mod.run_arch_gates(REPO_ROOT)
        self.assertTrue(ok, msg=f"Unexpected arch gate errors: {errors}")
        self.assertIn("notices=3/3_eq", summary)
        self.assertIn("abi_contract=strict", summary)

        def _make_valid_fixture(root: Path) -> None:
            for rel in (
                "resource/manifest.json",
                "resource/interface.json",
                "THIRD_PARTY_NOTICES.md",
                "resource/THIRD_PARTY_NOTICES.md",
                "app/src/main/assets/legal/THIRD_PARTY_NOTICES.md",
                "agent/include/petit/common/runtime/op_span.hpp",
                "core/src/main/kotlin/io/github/huanxin886/petitmeow/core/logging/OpTimingModels.kt",
                "app/src/main/java/com/aliothmoon/maafw/settings/AppSettings.kt",
                "app/src/main/AndroidManifest.xml",
                "build-logic/convention/src/main/kotlin/com/aliothmoon/maafw/gradle/AndroidApplicationConventionPlugin.kt",
                "app/build.gradle.kts",
            ):
                src = REPO_ROOT / rel
                dst = root / rel
                dst.parent.mkdir(parents=True, exist_ok=True)
                dst.write_bytes(src.read_bytes())

        with tempfile.TemporaryDirectory() as td:
            # 0) 空仓库触发多项失败
            ok_empty, empty_errors, _ = mod.run_arch_gates(Path(td) / "empty")
            self.assertFalse(ok_empty)
            self.assertGreaterEqual(len(empty_errors), 4)

            # 1) 变异 default: return "other" -> "misc" 必须被拦截（不再硬编码补 other）
            r1 = Path(td) / "m1"
            _make_valid_fixture(r1)
            p_span = r1 / "agent/include/petit/common/runtime/op_span.hpp"
            p_span.write_text(p_span.read_text(encoding="utf-8").replace('return "other";', 'return "misc";'), encoding="utf-8")
            ok1, errs1, _ = mod.run_arch_gates(r1)
            self.assertFalse(ok1)
            self.assertTrue(any("OpCategory mismatch" in e for e in errs1), msg=errs1)

            # 2) 清空 Kotlin OP_TIMING_ALLOWED_CATEGORIES 必须被拦截
            r2 = Path(td) / "m2"
            _make_valid_fixture(r2)
            p_kt = r2 / "core/src/main/kotlin/io/github/huanxin886/petitmeow/core/logging/OpTimingModels.kt"
            p_kt.write_text(
                re.sub(
                    r"OP_TIMING_ALLOWED_CATEGORIES\s*:\s*Set<String>\s*=\s*setOf\(.*?\)",
                    "OP_TIMING_ALLOWED_CATEGORIES: Set<String> = setOf()",
                    p_kt.read_text(encoding="utf-8"),
                    flags=re.S,
                ),
                encoding="utf-8",
            )
            ok2, errs2, _ = mod.run_arch_gates(r2)
            self.assertFalse(ok2)
            self.assertTrue(any("must not be empty" in e for e in errs2), msg=errs2)

            # 3) AndroidManifest 重复声明 io.sentry.auto-init="true" 必须被拦截
            r3 = Path(td) / "m3"
            _make_valid_fixture(r3)
            p_mf = r3 / "app/src/main/AndroidManifest.xml"
            p_mf.write_text(
                p_mf.read_text(encoding="utf-8").replace(
                    "</application>",
                    '<meta-data android:name="io.sentry.auto-init" android:value="true" /></application>',
                ),
                encoding="utf-8",
            )
            ok3, errs3, _ = mod.run_arch_gates(r3)
            self.assertFalse(ok3)
            self.assertTrue(any("io.sentry.auto-init" in e for e in errs3), msg=errs3)

            # 4) 嵌套 splits { density { ... } abi { ... } } 必须被拦截
            r4 = Path(td) / "m4"
            _make_valid_fixture(r4)
            p_gradle = r4 / "app/build.gradle.kts"
            p_gradle.write_text(
                p_gradle.read_text(encoding="utf-8") + "\nandroid { splits { density { enable = true } abi { enable = true } } }\n",
                encoding="utf-8",
            )
            ok4, errs4, _ = mod.run_arch_gates(r4)
            self.assertFalse(ok4)
            self.assertTrue(any("splits.abi" in e for e in errs4), msg=errs4)

    def test_check_pipeline_graph_accepts_valid_and_rejects_broken_fixtures(self) -> None:
        import importlib.util
        import sys

        spec = importlib.util.spec_from_file_location(
            "check_pipeline_graph", SCRIPTS_DIR / "check_pipeline_graph.py"
        )
        assert spec and spec.loader
        mod = importlib.util.module_from_spec(spec)
        sys.modules[spec.name] = mod
        spec.loader.exec_module(mod)

        # 实仓端到端校验（三轨齐全时必须 0 错误通过）
        ok_repo, repo_errs, repo_summary = mod.run_pipeline_graph_check(REPO_ROOT)
        self.assertTrue(ok_repo, msg=f"Live repo pipeline graph check failed: {repo_errs}")
        self.assertIn("actions=50/50", repo_summary)
        self.assertIn("recos=3/3", repo_summary)

        def _write_json(path: Path, obj: object) -> None:
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(json.dumps(obj, ensure_ascii=False, indent=2) + "\n", encoding="utf-8", newline="\n")

        def _make_fixture(root: Path) -> None:
            (root / "resource/resource/image/ui").mkdir(parents=True, exist_ok=True)
            (root / "resource/resource/image/ui/close_x.png").write_bytes(b"\x89PNG\r\n\x1a\n")
            _write_json(
                root / "resource/resource/pipeline/common_ui.json",
                {
                    "UiGuard": {
                        "recognition": "OCR",
                        "expected": ["重新连接"],
                        "action": "Custom",
                        "custom_action": "GuardAct",
                        "max_hit": 5,
                    },
                    "UiClose": {
                        "recognition": "TemplateMatch",
                        "template": "ui/close_x.png",
                        "action": "Click",
                        "max_hit": 3,
                    },
                },
            )
            _write_json(
                root / "resource/resource/pipeline/demo.json",
                {
                    "DemoEntry": {
                        "recognition": "DirectHit",
                        "action": "DoNothing",
                        "next": ["[JumpBack]UiGuard", "DemoLoop", "UiClose"],
                    },
                    "DemoLoop": {
                        "recognition": "Custom",
                        "custom_recognition": "SafeReco",
                        "action": "Click",
                        "max_hit": 6,
                        "next": [{"name": "UiGuard", "jump_back": True}, "DemoLoop", "UiClose"],
                    },
                },
            )
            _write_json(
                root / "resource/interface.json",
                {
                    "interface_version": 2,
                    "task": [{"name": "DemoEntry", "entry": "DemoEntry", "option": ["Demo_Max"]}],
                    "option": {
                        "Demo_Max": {
                            "type": "input",
                            "inputs": [{"name": "max_rounds", "pipeline_type": "int", "default": "6"}],
                            "pipeline_override": {"DemoLoop": {"max_hit": "{max_rounds}"}},
                        }
                    },
                },
            )
            p_act = root / "agent/src/maa_agent_actions.cpp"
            p_act.parent.mkdir(parents=True, exist_ok=True)
            p_act.write_text('const ActionReg kActions[] = { {"GuardAct", fn1} };\n', encoding="utf-8")
            p_rec = root / "agent/src/maa_agent_recognitions.cpp"
            p_rec.write_text('const RecognitionReg kRecognitions[] = { {"SafeReco", fn2} };\n', encoding="utf-8")
            p_kt = root / "app/src/main/java/com/aliothmoon/maafw/project/HotfixModels.kt"
            p_kt.parent.mkdir(parents=True, exist_ok=True)
            p_kt.write_text(
                'object HotfixRuntimeCapabilities {\n'
                '    val DEFAULT_SUPPORTED_CUSTOM_ACTIONS: Set<String> = setOf("GuardAct")\n'
                '    val DEFAULT_SUPPORTED_CUSTOM_RECOGNITIONS: Set<String> = setOf("SafeReco")\n'
                '}\n',
                encoding="utf-8",
            )

        with tempfile.TemporaryDirectory() as td:
            # 0) 合法夹具必须通过
            ok_root = Path(td) / "valid"
            _make_fixture(ok_root)
            ok, errs, summary = mod.run_pipeline_graph_check(ok_root)
            self.assertTrue(ok, msg=f"Valid fixture failed: {errs}")
            self.assertIn("actions=1/1", summary)
            self.assertIn("recos=1/1", summary)

            # 1) 悬空 next 引用拦截
            r1 = Path(td) / "dangling"
            _make_fixture(r1)
            _write_json(
                r1 / "resource/resource/pipeline/demo.json",
                {"DemoEntry": {"recognition": "DirectHit", "next": ["MissingNode"]}},
            )
            ok1, errs1, _ = mod.run_pipeline_graph_check(r1)
            self.assertFalse(ok1)
            self.assertTrue(any("dangling reference" in e and "MissingNode" in e for e in errs1), msg=errs1)

            # 2) 无 max_hit 有向环（含挂载有界 JumpBack 仍须拦截无界主环）
            r2 = Path(td) / "cycle"
            _make_fixture(r2)
            _write_json(
                r2 / "resource/resource/pipeline/demo.json",
                {
                    "DemoEntry": {"recognition": "DirectHit", "next": ["LoopA"]},
                    "LoopA": {"recognition": "OCR", "expected": ["A"], "next": ["[JumpBack]UiGuard", "LoopB"]},
                    "LoopB": {"recognition": "OCR", "expected": ["B"], "next": ["LoopA"]},
                    "DemoLoop": {"recognition": "Custom", "custom_recognition": "SafeReco", "max_hit": 6},
                },
            )
            ok2, errs2, _ = mod.run_pipeline_graph_check(r2)
            self.assertFalse(ok2)
            self.assertTrue(any("Unbounded cycle" in e for e in errs2), msg=errs2)

            # 3) 缺失 template 图片拦截
            r3 = Path(td) / "missing_tpl"
            _make_fixture(r3)
            (r3 / "resource/resource/image/ui/close_x.png").unlink()
            ok3, errs3, _ = mod.run_pipeline_graph_check(r3)
            self.assertFalse(ok3)
            self.assertTrue(any("missing template image" in e for e in errs3), msg=errs3)

            # 4) [JumpBack] 指向 DirectHit 节点拦截
            r4 = Path(td) / "jumpback_directhit"
            _make_fixture(r4)
            _write_json(
                r4 / "resource/resource/pipeline/demo.json",
                {
                    "DemoEntry": {"recognition": "DirectHit", "next": ["[JumpBack]BadDirect"]},
                    "BadDirect": {"recognition": "DirectHit", "action": "DoNothing", "max_hit": 3},
                    "DemoLoop": {"recognition": "Custom", "custom_recognition": "SafeReco", "max_hit": 6},
                },
            )
            ok4, errs4, _ = mod.run_pipeline_graph_check(r4)
            self.assertFalse(ok4)
            self.assertTrue(any("[JumpBack]" in e and "DirectHit" in e for e in errs4), msg=errs4)

            # 4b) 父节点有 max_hit 但 [JumpBack] 目标节点缺失 max_hit 也必须拦截（防无限抢占）
            r4b = Path(td) / "jumpback_unbounded_target"
            _make_fixture(r4b)
            _write_json(
                r4b / "resource/resource/pipeline/demo.json",
                {
                    "DemoEntry": {"recognition": "DirectHit", "max_hit": 3, "next": ["[JumpBack]UnboundedPopup", "DemoLoop"]},
                    "UnboundedPopup": {"recognition": "OCR", "expected": ["弹窗"]},
                    "DemoLoop": {"recognition": "Custom", "custom_recognition": "SafeReco", "max_hit": 6},
                },
            )
            ok4b, errs4b, _ = mod.run_pipeline_graph_check(r4b)
            self.assertFalse(ok4b)
            self.assertTrue(any("without positive max_hit on target node" in e for e in errs4b), msg=errs4b)

            # 5) 未注册 custom_recognition 拦截
            r5 = Path(td) / "unknown_reco"
            _make_fixture(r5)
            _write_json(
                r5 / "resource/resource/pipeline/demo.json",
                {
                    "DemoEntry": {"recognition": "DirectHit", "next": ["DemoLoop"]},
                    "DemoLoop": {
                        "recognition": "Custom",
                        "custom_recognition": "UnregisteredReco",
                        "max_hit": 6,
                    },
                },
            )
            ok5, errs5, _ = mod.run_pipeline_graph_check(r5)
            self.assertFalse(ok5)
            self.assertTrue(any("unregistered custom_recognition" in e for e in errs5), msg=errs5)

            # 6) C++ 与 Kotlin 能力集漂移拦截
            r6 = Path(td) / "drift"
            _make_fixture(r6)
            (r6 / "app/src/main/java/com/aliothmoon/maafw/project/HotfixModels.kt").write_text(
                'object HotfixRuntimeCapabilities {\n'
                '    val DEFAULT_SUPPORTED_CUSTOM_ACTIONS: Set<String> = setOf("GuardAct", "ExtraKtAct")\n'
                '    val DEFAULT_SUPPORTED_CUSTOM_RECOGNITIONS: Set<String> = emptySet()\n'
                '}\n',
                encoding="utf-8",
            )
            ok6, errs6, _ = mod.run_pipeline_graph_check(r6)
            self.assertFalse(ok6)
            self.assertTrue(any("CustomAction registry mismatch" in e for e in errs6), msg=errs6)
            self.assertTrue(any("CustomRecognition registry mismatch" in e for e in errs6), msg=errs6)

            # 7) interface.json pipeline_override 指向不存在节点拦截
            r7 = Path(td) / "bad_override"
            _make_fixture(r7)
            _write_json(
                r7 / "resource/interface.json",
                {
                    "interface_version": 2,
                    "task": [{"name": "DemoEntry", "entry": "DemoEntry"}],
                    "option": {
                        "BadOpt": {
                            "type": "switch",
                            "cases": [{"name": "on", "pipeline_override": {"GhostNode": {"max_hit": 3}}}],
                        }
                    },
                },
            )
            ok7, errs7, _ = mod.run_pipeline_graph_check(r7)
            self.assertFalse(ok7)
            self.assertTrue(any("GhostNode" in e for e in errs7), msg=errs7)

    def test_build_resource_pack_hotfix_mode_excludes_onnx_and_writes_valid_hotfix_json(self) -> None:
        if not PWSH_BIN:
            self.skipTest("pwsh not available")
        import zipfile

        with tempfile.TemporaryDirectory() as td:
            out_dir = Path(td)
            proc = subprocess.run(
                [
                    PWSH_BIN,
                    "-NoProfile",
                    "-File",
                    str(SCRIPTS_DIR / "build-resource-pack.ps1"),
                    "-Hotfix",
                    "-HotfixVersion",
                    "0.3.11-beta.1+hf.test",
                    "-OutDir",
                    str(out_dir),
                ],
                cwd=str(REPO_ROOT),
                capture_output=True,
                text=True,
                encoding="utf-8",
                errors="replace",
                timeout=60,
            )
            self.assertEqual(proc.returncode, 0, msg=proc.stderr + proc.stdout)
            zips = list(out_dir.glob("petitmeow-hotfix-*.zip"))
            self.assertEqual(len(zips), 1, msg=f"Expected 1 hotfix zip, found {zips}")
            zip_path = zips[0]
            sha_path = Path(str(zip_path) + ".sha256")
            self.assertTrue(sha_path.is_file())
            actual_sha = hashlib.sha256(zip_path.read_bytes()).hexdigest()
            self.assertTrue(sha_path.read_text(encoding="utf-8").startswith(actual_sha))

            with zipfile.ZipFile(zip_path) as zf:
                names = set(zf.namelist())
                self.assertIn("hotfix.json", names)
                self.assertIn("interface.json", names)
                self.assertFalse(any(n.lower().endswith(".onnx") for n in names))
                meta = json.loads(zf.read("hotfix.json").decode("utf-8"))
                self.assertEqual(meta["schema_version"], 1)
                self.assertEqual(meta["hotfix_version"], "0.3.11-beta.1+hf.test")
                self.assertGreaterEqual(int(meta["min_agent_abi_rev"]), 2026122208)
                self.assertGreater(len(meta["files"]), 100)
                # 抽验 3 个条目的字节大小与 SHA-256 精确一致（包含 compact 后的 interface.json）
                for entry in meta["files"][:3]:
                    raw = zf.read(entry["path"])
                    self.assertEqual(len(raw), entry["size"])
                    self.assertEqual(hashlib.sha256(raw).hexdigest(), entry["sha256"])

                # 打包态 interface.json 必须为 compact UTF-8（显著瘦身、保留中文、语义一致且不改仓库源文件）
                src_iface_bytes = (REPO_ROOT / "resource" / "interface.json").read_bytes()
                packed_iface_bytes = zf.read("interface.json")
                self.assertIn(b"\n", src_iface_bytes)
                self.assertNotIn(b"\n", packed_iface_bytes)
                self.assertLess(len(packed_iface_bytes), int(len(src_iface_bytes) * 0.75))
                self.assertIn("星布喵", packed_iface_bytes.decode("utf-8"))
                self.assertEqual(
                    json.loads(src_iface_bytes.decode("utf-8")),
                    json.loads(packed_iface_bytes.decode("utf-8")),
                )

    def test_build_resource_pack_all_release_packs_verify_only(self) -> None:
        if not PWSH_BIN:
            self.skipTest("pwsh not available")
        proc = subprocess.run(
            [
                PWSH_BIN,
                "-NoProfile",
                "-File",
                str(SCRIPTS_DIR / "build-resource-pack.ps1"),
                "-AllReleasePacks",
                "-VerifyOnly",
            ],
            cwd=str(REPO_ROOT),
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=60,
        )
        self.assertEqual(proc.returncode, 0, msg=proc.stderr + proc.stdout)
        for marker in (
            "标准主力版",
            "精简无模型版",
            "轻量热更补丁包",
            "模型热更包[all]",
            "FP32高精度扩展包",
        ):
            self.assertIn(marker, proc.stdout, msg=f"Missing verification mode {marker} in output:\n{proc.stdout}")

    def test_build_resource_pack_model_hotfix_single_and_batch_pack(self) -> None:
        if not PWSH_BIN:
            self.skipTest("pwsh not available")
        import zipfile

        with tempfile.TemporaryDirectory() as td:
            # 1) 单模型热更打包（仅 coastal_seg_int8）
            single_dir = Path(td) / "single"
            p1 = subprocess.run(
                [
                    PWSH_BIN, "-NoProfile", "-File", str(SCRIPTS_DIR / "build-resource-pack.ps1"),
                    "-ModelHotfix", "-ModelIds", "coastal_seg_int8",
                    "-HotfixVersion", "0.3.11-beta.1+m1", "-OutDir", str(single_dir),
                ],
                cwd=str(REPO_ROOT), capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=60,
            )
            self.assertEqual(p1.returncode, 0, msg=p1.stderr + p1.stdout)
            z1 = list(single_dir.glob("petitmeow-model-pack-single-coastal_seg_int8-*.zip"))
            self.assertEqual(len(z1), 1)
            with zipfile.ZipFile(z1[0]) as zf:
                meta = json.loads(zf.read("model-pack.json").decode("utf-8"))
                self.assertEqual(len(meta["models"]), 1)
                m = meta["models"][0]
                self.assertEqual(m["id"], "coastal_seg_int8")
                self.assertEqual(m["group"], "fishing")
                self.assertEqual(hashlib.sha256(zf.read(m["path"])).hexdigest(), m["sha256"])

            # 2) 按组分批模型热更打包（woodcutting 组：chop_tile_seg_int8 + chop_viewgen_seg_int8）
            batch_dir = Path(td) / "batch"
            p2 = subprocess.run(
                [
                    PWSH_BIN, "-NoProfile", "-File", str(SCRIPTS_DIR / "build-resource-pack.ps1"),
                    "-ModelHotfix", "-ModelGroup", "woodcutting", "-OutDir", str(batch_dir),
                ],
                cwd=str(REPO_ROOT), capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=60,
            )
            self.assertEqual(p2.returncode, 0, msg=p2.stderr + p2.stdout)
            z2 = list(batch_dir.glob("petitmeow-model-pack-woodcutting-*.zip"))
            self.assertEqual(len(z2), 1)
            with zipfile.ZipFile(z2[0]) as zf:
                meta2 = json.loads(zf.read("model-pack.json").decode("utf-8"))
                ids = {item["id"] for item in meta2["models"]}
                self.assertEqual(ids, {"chop_tile_seg_int8", "chop_viewgen_seg_int8"})
                for item in meta2["models"]:
                    self.assertEqual(hashlib.sha256(zf.read(item["path"])).hexdigest(), item["sha256"])


@unittest.skipUnless(PWSH_BIN, "pwsh not available in PATH")
class PowerShellGuardrailTests(unittest.TestCase):
    def _run_pwsh(
        self,
        args: list[str],
        *,
        env: dict[str, str] | None = None,
    ) -> subprocess.CompletedProcess[str]:
        assert PWSH_BIN is not None
        return subprocess.run(
            [PWSH_BIN, "-NoProfile", *args],
            cwd=str(REPO_ROOT),
            env=env,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=30,
        )

    def test_all_modified_ps1_files_have_zero_parse_errors(self) -> None:
        script_list = ",".join(
            f"'{(SCRIPTS_DIR / name).as_posix()}'"
            for name in (
                "dev-env.ps1",
                "record-round.ps1",
                "speed-run.ps1",
                "test-with-shots.ps1",
                "fast-build.ps1",
                "build-agent.ps1",
                "build-resource-pack.ps1",
                "build-slim-apk.ps1",
                "verify-all-gates.ps1",
            )
        )
        cmd = (
            f"$files = @({script_list}); "
            "foreach ($f in $files) { "
            "$t=$null; $e=$null; "
            "[void][System.Management.Automation.Language.Parser]::ParseFile($f,[ref]$t,[ref]$e); "
            "if ($e.Count -gt 0) { throw \"Parse error in $f`: $($e | Out-String)\" } "
            "}"
        )
        proc = self._run_pwsh(["-Command", cmd])
        self.assertEqual(proc.returncode, 0, msg=proc.stderr + proc.stdout)

    def test_fast_build_verify_config_only_succeeds_without_device(self) -> None:
        proc = self._run_pwsh(["-File", str(SCRIPTS_DIR / "fast-build.ps1"), "-VerifyConfigOnly"])
        self.assertEqual(proc.returncode, 0, msg=proc.stderr + proc.stdout)
        self.assertIn("io.github.huanxin886.petitmeow", proc.stdout)
        self.assertIn("abi=arm64-v8a", proc.stdout)
        self.assertIn("debugAbiProp=arm64-v8a", proc.stdout)

        proc_x64 = self._run_pwsh(["-File", str(SCRIPTS_DIR / "fast-build.ps1"), "-VerifyConfigOnly", "-Abi", "x86_64"])
        self.assertEqual(proc_x64.returncode, 0, msg=proc_x64.stderr + proc_x64.stdout)
        self.assertIn("abi=x86_64", proc_x64.stdout)
        self.assertIn("debugAbiProp=x86_64", proc_x64.stdout)

        proc_all = self._run_pwsh(["-File", str(SCRIPTS_DIR / "fast-build.ps1"), "-VerifyConfigOnly", "-Abi", "all"])
        self.assertEqual(proc_all.returncode, 0, msg=proc_all.stderr + proc_all.stdout)
        self.assertIn("abi=all", proc_all.stdout)
        self.assertIn("debugAbiProp=arm64-v8a,x86_64", proc_all.stdout)

        proc_bad = self._run_pwsh(["-File", str(SCRIPTS_DIR / "fast-build.ps1"), "-VerifyConfigOnly", "-Abi", "armeabi-v7a"])
        self.assertNotEqual(proc_bad.returncode, 0)

    def test_build_agent_variant_verification_blocks_mixing_and_tampering(self) -> None:
        build_agent = str(SCRIPTS_DIR / "build-agent.ps1")
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)

            # 1) 缺少变体清单必须拒绝
            _write_agent_dist(
                root,
                active_variant="release",
                abis_spec={
                    "arm64-v8a": ("release", b"ELF_ARM_REL"),
                    "x86_64": ("release", b"ELF_X86_REL"),
                },
                write_manifest=False,
            )
            p_missing = self._run_pwsh([
                "-File", build_agent,
                "-VerifyVariantOnly",
                "-ExpectedVariant", "release",
                "-Abi", "all",
                "-RepoRootOverride", str(root),
            ])
            self.assertNotEqual(p_missing.returncode, 0)

            # 2) 合法 release 清单 -> release 校验通过，debug 校验拒绝
            _write_agent_dist(
                root,
                active_variant="release",
                abis_spec={
                    "arm64-v8a": ("release", b"ELF_ARM_REL"),
                    "x86_64": ("release", b"ELF_X86_REL"),
                },
                write_manifest=True,
            )
            p_ok = self._run_pwsh([
                "-File", build_agent,
                "-VerifyVariantOnly",
                "-ExpectedVariant", "release",
                "-Abi", "all",
                "-RepoRootOverride", str(root),
            ])
            self.assertEqual(p_ok.returncode, 0, msg=p_ok.stderr + p_ok.stdout)

            p_wrong_var = self._run_pwsh([
                "-File", build_agent,
                "-VerifyVariantOnly",
                "-ExpectedVariant", "debug",
                "-Abi", "all",
                "-RepoRootOverride", str(root),
            ])
            self.assertNotEqual(p_wrong_var.returncode, 0)

            # 3) 单 ABI 产物被另一变体手工覆写（SHA 漂移）必须拦截
            (root / "agent-dist" / "x86_64" / "jniLibs" / "libpetit_agent.so").write_bytes(b"ELF_X86_DBG")
            p_tampered = self._run_pwsh([
                "-File", build_agent,
                "-VerifyVariantOnly",
                "-ExpectedVariant", "release",
                "-Abi", "all",
                "-RepoRootOverride", str(root),
            ])
            self.assertNotEqual(p_tampered.returncode, 0)

            # 4) 即使仅校验单 ABI，若磁盘上另一 ABI 存在且变体混装也必须拦截
            _write_agent_dist(
                root,
                active_variant="release",
                abis_spec={
                    "arm64-v8a": ("release", b"ELF_ARM_REL"),
                    "x86_64": ("debug", b"ELF_X86_DBG"),
                },
                write_manifest=True,
            )
            p_mixed = self._run_pwsh([
                "-File", build_agent,
                "-VerifyVariantOnly",
                "-ExpectedVariant", "release",
                "-Abi", "arm64-v8a",
                "-RepoRootOverride", str(root),
            ])
            self.assertNotEqual(p_mixed.returncode, 0)

            # 5) 篡改 libpetit_agent_inproc.so 内容后 SHA-256 校验必须拦截
            _write_agent_dist(
                root,
                active_variant="release",
                abis_spec={
                    "arm64-v8a": ("release", b"ELF_ARM_REL"),
                    "x86_64": ("release", b"ELF_X86_REL"),
                },
                write_manifest=True,
            )
            (root / "agent-dist" / "arm64-v8a" / "jniLibs" / "libpetit_agent_inproc.so").write_bytes(
                b"TAMPERED_INPROC_SO"
            )
            p_inproc_tampered = self._run_pwsh([
                "-File", build_agent,
                "-VerifyVariantOnly",
                "-ExpectedVariant", "release",
                "-Abi", "all",
                "-RepoRootOverride", str(root),
            ])
            self.assertNotEqual(p_inproc_tampered.returncode, 0)

            # 6) 缺少 libpetit_agent_inproc.so 时必须拦截
            (root / "agent-dist" / "arm64-v8a" / "jniLibs" / "libpetit_agent_inproc.so").unlink()
            p_inproc_missing = self._run_pwsh([
                "-File", build_agent,
                "-VerifyVariantOnly",
                "-ExpectedVariant", "release",
                "-Abi", "all",
                "-RepoRootOverride", str(root),
            ])
            self.assertNotEqual(p_inproc_missing.returncode, 0)

    def test_dev_env_token_precedence_and_sdk_dir_adb_detection(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            fake_sdk = root / "android-sdk"
            adb_name = "adb.exe" if os.name == "nt" else "adb"
            fake_adb = fake_sdk / "platform-tools" / adb_name
            fake_adb.parent.mkdir(parents=True, exist_ok=True)
            fake_adb.write_text("stub", encoding="utf-8")

            tok_local = "1" * 64
            tok_debug = "2" * 64
            tok_mcp = "3" * 64
            escaped_sdk = str(fake_sdk).replace("\\", "\\\\").replace(":", "\\:")
            (root / "local.properties").write_text(
                f"sdk.dir={escaped_sdk}\npetit.mcp.debug.token={tok_local}\n",
                encoding="utf-8",
            )

            dev_env_ps1 = (SCRIPTS_DIR / "dev-env.ps1").as_posix()
            root_posix = root.as_posix()
            base_env = dict(os.environ)
            base_env.pop("PETITMEOW_MCP_TOKEN", None)
            base_env.pop("PETIT_MCP_DEBUG_TOKEN", None)
            base_env.pop("ANDROID_HOME", None)
            base_env.pop("ANDROID_SDK_ROOT", None)

            # 1) 从 local.properties 读取 token
            p1 = self._run_pwsh(
                ["-Command", f". '{dev_env_ps1}'; Resolve-PetitMcpToken -RepoRoot '{root_posix}'"],
                env=base_env,
            )
            self.assertEqual(p1.returncode, 0, msg=p1.stderr)
            self.assertEqual(p1.stdout.strip(), tok_local)

            # 2) PETIT_MCP_DEBUG_TOKEN 覆盖 local.properties
            env2 = dict(base_env, PETIT_MCP_DEBUG_TOKEN=tok_debug)
            p2 = self._run_pwsh(
                ["-Command", f". '{dev_env_ps1}'; Resolve-PetitMcpToken -RepoRoot '{root_posix}'"],
                env=env2,
            )
            self.assertEqual(p2.returncode, 0, msg=p2.stderr)
            self.assertEqual(p2.stdout.strip(), tok_debug)

            # 3) PETITMEOW_MCP_TOKEN 最高优先级
            env3 = dict(env2, PETITMEOW_MCP_TOKEN=tok_mcp)
            p3 = self._run_pwsh(
                ["-Command", f". '{dev_env_ps1}'; Resolve-PetitMcpToken -RepoRoot '{root_posix}'"],
                env=env3,
            )
            self.assertEqual(p3.returncode, 0, msg=p3.stderr)
            self.assertEqual(p3.stdout.strip(), tok_mcp)

            # 4) 缺密报错且不回显密钥
            empty_root = root / "empty"
            empty_root.mkdir()
            p_missing = self._run_pwsh(
                ["-Command", f". '{dev_env_ps1}'; Resolve-PetitMcpToken -RepoRoot '{empty_root.as_posix()}'"],
                env=base_env,
            )
            self.assertNotEqual(p_missing.returncode, 0)

            env_bad = dict(base_env, PETITMEOW_MCP_TOKEN="SECRET_MUST_NOT_BE_ECHOED")
            p_bad = self._run_pwsh(
                ["-Command", f". '{dev_env_ps1}'; Resolve-PetitMcpToken -RepoRoot '{empty_root.as_posix()}'"],
                env=env_bad,
            )
            self.assertNotEqual(p_bad.returncode, 0)
            self.assertNotIn("SECRET_MUST_NOT_BE_ECHOED", p_bad.stderr + p_bad.stdout)

            # 5) local.properties sdk.dir 自动探测 adb（清空 PATH/ANDROID_HOME 后）
            env_adb = dict(base_env, PATH="")
            p_adb = self._run_pwsh(
                ["-Command", f". '{dev_env_ps1}'; Resolve-PetitAdbPath -RepoRoot '{root_posix}'"],
                env=env_adb,
            )
            self.assertEqual(p_adb.returncode, 0, msg=p_adb.stderr)
            self.assertEqual(Path(p_adb.stdout.strip()).resolve(), fake_adb.resolve())

    def test_ci_mirrorchyan_and_hotfix_distribution_contracts(self) -> None:
        wf_dir = REPO_ROOT / ".github" / "workflows"
        mirror_yml = (wf_dir / "mirrorchyan_release.yml").read_text(encoding="utf-8")
        build_yml = (wf_dir / "_build-and-check.yml").read_text(encoding="utf-8")
        hotfix_yml = (wf_dir / "hotfix-release.yml").read_text(encoding="utf-8")
        ci_yml = (wf_dir / "ci.yml").read_text(encoding="utf-8")
        release_yml = (wf_dir / "release.yml").read_text(encoding="utf-8")

        # 1) Mirror酱 主分发必须保留（arm64-v8a、x86_64、universal 与标准资源包），配置/模型 Mirror酱 热更 job 与输入必须已移除
        self.assertIn("PetitMeow-*-arm64-v8a.apk", mirror_yml)
        self.assertIn("PetitMeow-*-x86_64.apk", mirror_yml)
        self.assertIn("PetitMeow-*-universal.apk", mirror_yml)
        self.assertIn("petitmeow-resource-v!(*-lite).zip", mirror_yml)
        self.assertNotIn("mirrorchyan-hotfix:", mirror_yml)
        self.assertNotIn("MIRRORCHYAN_HOTFIX_RID", mirror_yml)
        self.assertNotIn("hotfix_rid", mirror_yml)
        self.assertNotIn("mirrorchyan-model-hotfix:", mirror_yml)
        self.assertNotIn("MIRRORCHYAN_MODEL_RID", mirror_yml)
        self.assertNotIn("sync_model", mirror_yml)
        self.assertNotIn("model_rid", mirror_yml)

        # 2) _build-and-check.yml 校验与打包必须覆盖全套资源/热更/模型包（单进程 -AllReleasePacks 合并冷启），
        #    补齐 Android 37 / build-tools 36.1.0 SDK 缓存与 ccache，单测默认关闭（本地已验，按需手动开启）
        agent_yml = (wf_dir / "_build-agent.yml").read_text(encoding="utf-8")
        pack_ps1 = (SCRIPTS_DIR / "build-resource-pack.ps1").read_text(encoding="utf-8")
        self.assertIn("build-resource-pack.ps1 -AllReleasePacks -VerifyOnly", build_yml)
        self.assertIn("build-resource-pack.ps1 -AllReleasePacks -OutDir ci-dist", build_yml)
        self.assertIn('Invoke-ResourceOrHotfixPack -Mode "hotfix"', pack_ps1)
        self.assertIn('Invoke-ModelHotfixPack -TargetGroup $grp', pack_ps1)
        self.assertIn("platforms/android-37.0", build_yml)
        self.assertIn("build-tools/36.1.0", build_yml)
        self.assertIn("ccache", build_yml)
        self.assertIn("prebuilt_agent_artifact:", build_yml)
        self.assertIn("include-hidden-files: true", agent_yml)
        self.assertIn("ccache", agent_yml)
        self.assertIn("-VerifyVariantOnly -ExpectedVariant release", agent_yml)
        self.assertFalse((wf_dir / "_build-agent.yml").read_bytes().startswith(b"\xef\xbb\xbf"))
        self.assertRegex(build_yml, r"run_unit_tests:\r?\n(?:[ \t]+.*\r?\n){1,4}[ \t]+default:\s*false\b")

        # 3) ci.yml 与 release.yml 共享一次 Android Agent 构建（6->2 遍 NDK），发版默认跳过重复单元测试，保留 App 主程序 Mirror酱 分发，且不再透传 sync_model
        for name, text in (("ci.yml", ci_yml), ("release.yml", release_yml)):
            self.assertRegex(text, r"run_unit_tests:\r?\n(?:[ \t]+.*\r?\n){1,4}[ \t]+default:\s*false\b", msg=name)
            self.assertIn("github.event_name == 'workflow_dispatch' && inputs.run_unit_tests == true", text, msg=name)
            self.assertIn("uses: ./.github/workflows/_build-agent.yml", text, msg=name)
            self.assertIn("prebuilt_agent_artifact:", text, msg=name)
            self.assertIn("mirrorchyan_release.yml", text, msg=name)
            self.assertNotIn("sync_model", text, msg=name)

        # 4) 独立 hotfix-release.yml 必须跑静态门禁、打配置热更包（仅走 GitHub Releases，不再触发 Mirror酱 同步）
        self.assertIn("scripts/check_pipeline_graph.py", hotfix_yml)
        self.assertIn("build-resource-pack.ps1 -Hotfix -HotfixVersion", hotfix_yml)
        self.assertNotIn("mirrorchyan_release.yml", hotfix_yml)
        self.assertNotIn("MIRRORCHYAN_HOTFIX_RID", hotfix_yml)
        self.assertNotIn("MIRRORCHYAN_MODEL_RID", hotfix_yml)
        self.assertNotIn("sync_model", hotfix_yml)
        self.assertFalse((wf_dir / "hotfix-release.yml").read_bytes().startswith(b"\xef\xbb\xbf"))


if __name__ == "__main__":
    unittest.main(verbosity=2)
