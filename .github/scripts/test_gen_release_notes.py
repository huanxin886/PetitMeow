#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""gen_release_notes.py 的离线单元测试（零第三方依赖）。"""
from __future__ import annotations

import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import gen_release_notes as mod


def _init_repo(root: Path) -> None:
    subprocess.run(["git", "init", "-b", "main"], cwd=str(root), check=True, capture_output=True)
    subprocess.run(["git", "config", "user.name", "PetitMeow Test"], cwd=str(root), check=True, capture_output=True)
    subprocess.run(["git", "config", "user.email", "test@petitmeow.local"], cwd=str(root), check=True, capture_output=True)
    subprocess.run(["git", "config", "commit.gpgsign", "false"], cwd=str(root), check=True, capture_output=True)
    subprocess.run(["git", "config", "tag.gpgsign", "false"], cwd=str(root), check=True, capture_output=True)


def _commit(root: Path, filename: str, content: str, message: str) -> str:
    path = root / filename
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(content, encoding="utf-8", newline="\n")
    subprocess.run(["git", "add", filename], cwd=str(root), check=True, capture_output=True)
    subprocess.run(["git", "commit", "-m", message], cwd=str(root), check=True, capture_output=True)
    return subprocess.run(
        ["git", "rev-parse", "HEAD"], cwd=str(root), check=True, capture_output=True, text=True
    ).stdout.strip()


def _tag(root: Path, name: str, ref: str = "HEAD") -> None:
    subprocess.run(["git", "tag", name, ref], cwd=str(root), check=True, capture_output=True)


class ClassifyCommitTest(unittest.TestCase):
    def test_conventional_commits_and_scope_cleaning(self) -> None:
        self.assertEqual(
            mod.classify_commit("feat(config): add server selector and bilibili"),
            ("feat", "[config] add server selector and bilibili"),
        )
        self.assertEqual(
            mod.classify_commit("fix(patrol): recover joystick drop on sprint tap"),
            ("fix", "[patrol] recover joystick drop on sprint tap"),
        )
        self.assertEqual(
            mod.classify_commit("perf(agent): 面板像素直判提到 OCR 之前"),
            ("opt", "[agent] 面板像素直判提到 OCR 之前"),
        )
        self.assertEqual(
            mod.classify_commit("refactor(tasks): remove preset and category bars"),
            ("opt", "[tasks] remove preset and category bars"),
        )
        self.assertEqual(
            mod.classify_commit("tune(agent): 远海鱼影门槛 360 放到 480"),
            ("opt", "[agent] 远海鱼影门槛 360 放到 480"),
        )
        # 已含 [模块] 标签时不重复叠加括号
        self.assertEqual(
            mod.classify_commit("feat(nav): [导航] 接入缓存地图"),
            ("feat", "[导航] 接入缓存地图"),
        )
        self.assertEqual(
            mod.classify_commit("feat: [钓鱼] 支持大鱼控线"),
            ("feat", "[钓鱼] 支持大鱼控线"),
        )

    def test_breaking_and_removal_commits(self) -> None:
        self.assertEqual(
            mod.classify_commit("feat(ui)!: 统一新版配置结构"),
            ("breaking", "[ui] 统一新版配置结构"),
        )
        self.assertEqual(
            mod.classify_commit("remove(legacy): 移除旧版兼容通道"),
            ("breaking", "[legacy] 移除旧版兼容通道"),
        )
        self.assertEqual(
            mod.classify_commit('Revert "feat(patrol): experimental sprint mode"'),
            ("breaking", "回滚：[patrol] experimental sprint mode"),
        )
        self.assertEqual(
            mod.classify_commit("BREAKING CHANGE: drop Android 8 support"),
            ("breaking", "drop Android 8 support"),
        )
        self.assertEqual(
            mod.classify_commit("下线旧版离线校准入口"),
            ("breaking", "下线旧版离线校准入口"),
        )

    def test_chinese_keyword_fallback(self) -> None:
        self.assertEqual(
            mod.classify_commit("新增：支持双服账号切换"),
            ("feat", "支持双服账号切换"),
        )
        self.assertEqual(
            mod.classify_commit("支持 [B服] 快速登录"),
            ("feat", "支持 [B服] 快速登录"),
        )
        self.assertEqual(
            mod.classify_commit("修复码头脱困卡死问题"),
            ("fix", "修复码头脱困卡死问题"),
        )
        self.assertEqual(
            mod.classify_commit("优化寻路内存占用"),
            ("opt", "优化寻路内存占用"),
        )

    def test_filters_dev_noise_and_merges(self) -> None:
        noise = [
            "chore(release): bump metadata to v0.3.5-beta.2",
            "chore(model): update fish_det and coastal_seg",
            "ci(workflows): default to build-only fast release",
            "build(gradle): upgrade agp to 8.9",
            "docs(readme): update install guide",
            "test(privileged): update root spawn command assertions",
            "release(v0.3.4): 发布 v0.3.4 正式版",
            "wip(patrol): checkpoint draft",
            "Merge pull request #11 from huanxin886/future/p0-hardening",
            "Merge branch 'main' into feature/x",
            "v0.3.5",
            "feat(ci): add automated contributors sync workflow",
            "fix(ci): add ort for tests and gate to main",
        ]
        for msg in noise:
            with self.subTest(msg=msg):
                self.assertEqual(mod.classify_commit(msg), (None, ""))


class PreviousTagSelectionTest(unittest.TestCase):
    def test_stable_release_compares_against_previous_stable_skipping_beta_and_preview(self) -> None:
        candidates = [
            ("v0.3.5-beta.2", 1),
            ("v0.3.5-beta.1", 10),
            ("v0.3.5-preview.20261211.630", 15),
            ("v0.3.4", 25),
            ("v0.3.3", 50),
        ]
        self.assertEqual(mod.select_previous_tag("v0.3.5", candidates), "v0.3.4")

    def test_beta_release_compares_against_previous_non_preview_tag(self) -> None:
        candidates = [
            ("v0.3.5-preview.20261212.640", 3),
            ("v0.3.5-beta.1", 12),
            ("v0.3.4", 40),
        ]
        self.assertEqual(mod.select_previous_tag("v0.3.5-beta.2", candidates), "v0.3.5-beta.1")

        # 首个 beta 对比上一个正式版，跳过中间 preview
        first_beta_candidates = [
            ("v0.3.5-preview.20261211.630", 5),
            ("v0.3.4", 30),
        ]
        self.assertEqual(mod.select_previous_tag("v0.3.5-beta.1", first_beta_candidates), "v0.3.4")

    def test_preview_release_uses_nearest_semver_tag(self) -> None:
        candidates = [
            ("v0.3.5-preview.20261211.630", 2),
            ("v0.3.4", 15),
        ]
        self.assertEqual(
            mod.select_previous_tag("v0.3.5-preview.20261212.632", candidates),
            "v0.3.5-preview.20261211.630",
        )


class RenderAndGitRepoTest(unittest.TestCase):
    def test_render_omits_empty_sections_and_shows_folded_count(self) -> None:
        res = mod.build_release_notes_from_subjects(
            [
                "feat(ui): 新增深色主题",
                "feat(ui): 新增深色主题",  # 重复条目去重
                "fix(nav): 修复寻路卡点",
                "chore(release): bump version",
                "docs: 补全说明",
            ],
            base_ref="v0.3.4",
            head_ref="v0.3.5",
        )
        md = mod.render_markdown(
            res,
            compare_url="https://github.com/huanxin886/PetitMeow/compare/v0.3.4...v0.3.5",
        )
        self.assertIn("### ✨ 新功能", md)
        self.assertIn("- [ui] 新增深色主题", md)
        self.assertEqual(md.count("新增深色主题"), 1)
        self.assertIn("### 🐛 Bug 修复", md)
        self.assertNotIn("### ⚡ 优化调整", md)
        self.assertNotIn("### ⚠️ 移除与变更", md)
        self.assertIn("> 另有 2 项杂项/细节改动", md)
        self.assertIn("compare/v0.3.4...v0.3.5", md)

    def test_git_repo_end_to_end_and_first_tag_fallback(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            _init_repo(root)
            _commit(root, "a.txt", "1", "feat(core): 首个功能")
            _commit(root, "b.txt", "1", "chore: 初始化配置")
            _tag(root, "v0.1.0")

            # 首个 tag：无前序 tag 时安全降级
            first = mod.generate_release_notes(root, tag="v0.1.0")
            self.assertIsNone(first.base_ref)
            self.assertEqual(first.categories["feat"], ["[core] 首个功能"])
            self.assertEqual(first.folded_count, 1)

            # 预发布 tag
            _commit(root, "c.txt", "1", "fix(agent): 修复掉帧")
            _tag(root, "v0.2.0-preview.20261212.10")
            _commit(root, "d.txt", "1", "feat(about): 添加贡献者头像")
            _tag(root, "v0.2.0-beta.1")
            _commit(root, "e.txt", "1", "perf(nav): 提升建图速度")
            _commit(root, "f.txt", "1", "remove(legacy): 移除旧入口")
            _commit(root, "g.txt", "1", "chore(release): bump metadata")
            _tag(root, "v0.2.0")

            # beta.1 跳过 preview，对比 v0.1.0
            beta = mod.generate_release_notes(root, tag="v0.2.0-beta.1")
            self.assertEqual(beta.base_ref, "v0.1.0")
            self.assertEqual(beta.categories["feat"], ["[about] 添加贡献者头像"])
            self.assertEqual(beta.categories["fix"], ["[agent] 修复掉帧"])

            # 正式版 v0.2.0 跳过 preview 与 beta.1，完整对比 v0.1.0
            stable = mod.generate_release_notes(root, tag="v0.2.0")
            self.assertEqual(stable.base_ref, "v0.1.0")
            self.assertEqual(stable.categories["feat"], ["[about] 添加贡献者头像"])
            self.assertEqual(stable.categories["fix"], ["[agent] 修复掉帧"])
            self.assertEqual(stable.categories["opt"], ["[nav] 提升建图速度"])
            self.assertEqual(stable.categories["breaking"], ["[legacy] 移除旧入口"])
            self.assertEqual(stable.folded_count, 1)


if __name__ == "__main__":
    unittest.main(verbosity=2)
