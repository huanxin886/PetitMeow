#!/usr/bin/env python3
"""M5 模块化 interface.json 编译器的 100% 语义等价性与守门回归测试。

验证要点：
1. 对比 `git show eabb5a54:resource/interface.json` 与新生成 `resource/interface.json`，
   除刻意白名单变更（37 条任务按 D9 表新增 `maturity`、2 条任务 `label` 去括号、
   顶层 `description` 32→37 与去括号）外，其余全部字段与 292 个选项 100% 深度相等。
2. 校验 `config/interface_src/` 源码文件编码、单文件 <=800 行纪律与净瘦身 >=40%。
3. 校验 `--check` 零漂移模式（正常返回 0，漂移返回 1）及非法配置报错守门。
"""

from __future__ import annotations

import copy
import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
SCRIPTS_DIR = REPO_ROOT / "scripts"
if str(SCRIPTS_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPTS_DIR))

import build_interface_json as compiler  # noqa: E402

BASELINE_REV = "eabb5a54"
SRC_DIR = REPO_ROOT / "config" / "interface_src"
OUT_PATH = REPO_ROOT / "resource" / "interface.json"

EXPECTED_EXPERIMENTAL = {
    "PetitExtendedDaily",
    "PetitPlanetBlueprintBuild",
    "PetitInspectUI",
}
EXPECTED_NEW = {
    "PetitInlandLakeFishing",
    "PetitAlbumSync",
    "PetitCoastalPickup",
    "PetitCustomSequence",
    "PetitAutoWoodcutting",
    "PetitIslandMapInit",
    "PetitIslandMapUpdate",
}
EXPECTED_LABEL_CHANGES = {
    "PetitExtendedDaily": ("扩展日常子任务（试验）", "扩展日常子任务"),
    "PetitPlanetBlueprintBuild": ("星球蓝图自动建设（实验性）", "星球蓝图自动建设"),
}


def _load_baseline_bytes() -> bytes:
    return subprocess.check_output(
        ["git", "show", f"{BASELINE_REV}:resource/interface.json"],
        cwd=REPO_ROOT,
    )


class TestBuildInterfaceJson(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.baseline_bytes = _load_baseline_bytes()
        cls.baseline_text = cls.baseline_bytes.decode("utf-8")
        cls.baseline = json.loads(cls.baseline_text)
        cls.compiled = compiler.build_interface_dict(SRC_DIR)
        cls.rendered = compiler.render_interface_json(cls.compiled)
        cls.disk_bytes = OUT_PATH.read_bytes()
        cls.disk_data = json.loads(cls.disk_bytes.decode("utf-8"))

    def test_disk_file_matches_compiler_byte_for_byte(self) -> None:
        self.assertFalse(self.disk_bytes.startswith(b"\xef\xbb\xbf"), "resource/interface.json 严禁含 UTF-8 BOM")
        self.assertTrue(self.rendered.endswith("\n"), "resource/interface.json 必须保留尾部换行")
        self.assertEqual(self.disk_bytes, self.rendered.encode("utf-8"))
        self.assertEqual(compiler.main(["--check"]), 0)

    def test_immutable_metadata_and_sections_100_percent_equal(self) -> None:
        self.assertEqual(self.disk_data["version"], "0.3.11-beta.1")
        self.assertEqual(self.disk_data["interface_version"], 2)

        immutable_keys = [
            "interface_version",
            "name",
            "label",
            "version",
            "mirrorchyan_rid",
            "mirrorchyan_multiplatform",
            "welcome",
            "contact",
            "license",
            "github",
            "telemetry",
            "icon",
            "controller",
            "resource",
            "agent",
            "global_option",
            "group",
            "preset",
        ]
        self.assertEqual(list(self.disk_data.keys()), list(self.baseline.keys()))
        for key in immutable_keys:
            self.assertEqual(
                self.disk_data[key],
                self.baseline[key],
                f"顶层字段 {key} 发生意外变更",
            )

    def test_top_level_description_whitelisted_update(self) -> None:
        old_desc = self.baseline["description"]
        new_desc = self.disk_data["description"]
        expected_desc = old_desc.replace("星球蓝图自动建设（实验性）", "星球蓝图自动建设").replace(
            "共 32 项任务", "共 37 项任务"
        )
        self.assertIn("共 37 项任务", new_desc)
        self.assertNotIn("共 32 项任务", new_desc)
        self.assertNotIn("（实验性）", new_desc)
        self.assertEqual(new_desc, expected_desc)

    def test_all_292_options_100_percent_deep_equal(self) -> None:
        self.assertEqual(len(self.baseline["option"]), 292)
        self.assertEqual(len(self.disk_data["option"]), 292)
        self.assertEqual(set(self.disk_data["option"].keys()), set(self.baseline["option"].keys()))
        for opt_key, base_opt in self.baseline["option"].items():
            self.assertEqual(
                self.disk_data["option"][opt_key],
                base_opt,
                f"选项 {opt_key} 编译结果与基线不一致",
            )

    def test_all_37_tasks_maturity_labels_and_semantic_equivalence(self) -> None:
        base_tasks = self.baseline["task"]
        new_tasks = self.disk_data["task"]
        self.assertEqual(len(base_tasks), 37)
        self.assertEqual(len(new_tasks), 37)

        maturity_counts = {"stable": 0, "new": 0, "experimental": 0}
        normalized_new_tasks = []

        for base_t, new_t in zip(base_tasks, new_tasks):
            name = base_t["name"]
            self.assertEqual(new_t["name"], name, "任务顺序不得漂移")

            if name in EXPECTED_EXPERIMENTAL:
                expected_mat = "experimental"
            elif name in EXPECTED_NEW:
                expected_mat = "new"
            else:
                expected_mat = "stable"

            self.assertEqual(
                new_t.get("maturity"),
                expected_mat,
                f"任务 {name} 的 maturity 与 D9 分级表不符",
            )
            maturity_counts[expected_mat] += 1

            if name in ("PetitExtendedDaily", "PetitInspectUI"):
                self.assertEqual(new_t.get("group"), ["developer"], f"{name} 必须保留 developer 分组")

            # 构造剥离白名单变更后的副本，断言其余所有字段 100% 深度相等
            reverted = copy.deepcopy(new_t)
            del reverted["maturity"]
            if name in EXPECTED_LABEL_CHANGES:
                old_lbl, new_lbl = EXPECTED_LABEL_CHANGES[name]
                self.assertEqual(base_t["label"], old_lbl)
                self.assertEqual(new_t["label"], new_lbl)
                reverted["label"] = old_lbl
            else:
                self.assertEqual(new_t["label"], base_t["label"])

            normalized_new_tasks.append(reverted)

        self.assertEqual(maturity_counts, {"stable": 27, "new": 7, "experimental": 3})
        self.assertEqual(normalized_new_tasks, base_tasks)

    def test_source_tree_line_budget_and_net_reduction(self) -> None:
        src_files = sorted(SRC_DIR.rglob("*.json"))
        self.assertGreaterEqual(len(src_files), 10)
        total_src_lines = 0
        for path in src_files:
            raw = path.read_bytes()
            self.assertFalse(raw.startswith(b"\xef\xbb\xbf"), f"源码文件 {path} 严禁含 UTF-8 BOM")
            line_count = len(raw.decode("utf-8").splitlines())
            self.assertLessEqual(line_count, 800, f"源码文件 {path} 超过 800 行上限（实测 {line_count}）")
            total_src_lines += line_count

        baseline_lines = len(self.baseline_text.splitlines())
        reduction_ratio = 1.0 - (total_src_lines / baseline_lines)
        self.assertGreaterEqual(
            reduction_ratio,
            0.40,
            f"源码总行数净瘦身不足 40%（源码 {total_src_lines} vs 基线 {baseline_lines}，净减 {reduction_ratio:.1%}）",
        )

    def test_check_mode_detects_drift_and_rejects_invalid_maturity(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            tmp_root = Path(tmp)
            drifted = tmp_root / "interface.json"
            with drifted.open("w", encoding="utf-8", newline="\n") as fp:
                fp.write(self.rendered + " ")
            self.assertEqual(
                compiler.main(["--src", str(SRC_DIR), "--out", str(drifted), "--check"]),
                1,
            )

            # 校验非法 maturity 会被编译期拦截
            bad_task_file = tmp_root / "bad_tasks.json"
            bad_task_file.write_text(
                json.dumps([{"name": "PetitBad", "maturity": "beta"}]),
                encoding="utf-8",
            )
            with self.assertRaises(ValueError):
                compiler._compile_tasks(
                    tmp_root,
                    {"task_files": ["bad_tasks.json"], "task_order": ["PetitBad"]},
                )

        with self.assertRaises(ValueError):
            compiler._resolve_option_spec(
                {"$use": "nonexistent_template"},
                {},
                opt_name="Bad_Opt",
            )


if __name__ == "__main__":
    unittest.main()
