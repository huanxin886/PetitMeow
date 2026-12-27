#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""ci_preview_version.py 版本驱动发版判定逻辑的离线单元测试。"""
from __future__ import annotations

import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import ci_preview_version as mod

SCRIPT_PATH = Path(__file__).resolve().parent / "ci_preview_version.py"


def _init_git_repo(root: Path) -> None:
    subprocess.run(["git", "init", "-b", "main"], cwd=str(root), check=True, capture_output=True)
    subprocess.run(["git", "config", "user.name", "PetitMeow Test"], cwd=str(root), check=True, capture_output=True)
    subprocess.run(["git", "config", "user.email", "test@petitmeow.local"], cwd=str(root), check=True, capture_output=True)
    subprocess.run(["git", "config", "commit.gpgsign", "false"], cwd=str(root), check=True, capture_output=True)
    subprocess.run(["git", "config", "tag.gpgsign", "false"], cwd=str(root), check=True, capture_output=True)


def _git_commit_files(root: Path, files: dict[str, str], message: str) -> str:
    for rel_path, content in files.items():
        target = root / rel_path
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_text(content, encoding="utf-8", newline="\n")
        subprocess.run(["git", "add", rel_path], cwd=str(root), check=True, capture_output=True)
    subprocess.run(["git", "commit", "-m", message], cwd=str(root), check=True, capture_output=True)
    res = subprocess.run(["git", "rev-parse", "HEAD"], cwd=str(root), check=True, capture_output=True, text=True)
    return res.stdout.strip().lower()


def _manifest_json(version: str, model_sha: str = "aaa111") -> str:
    return json.dumps(
        {
            "name": "petitmeow-resource",
            "version": version,
            "models": [{"path": "resource/model/ocr/det.onnx", "sha256": model_sha}],
        },
        ensure_ascii=False,
        indent=2,
    ) + "\n"


def _interface_json(version: str) -> str:
    return json.dumps(
        {
            "interface_version": 2,
            "name": "PetitMeow",
            "version": version,
        },
        ensure_ascii=False,
        indent=2,
    ) + "\n"


def _run_script(
    repo: Path,
    *extra_args: str,
    check: bool = True,
) -> tuple[subprocess.CompletedProcess[str], dict[str, str]]:
    out_file = repo / ".tmp_github_output.txt"
    if out_file.exists():
        out_file.unlink()
    proc = subprocess.run(
        [
            sys.executable,
            str(SCRIPT_PATH),
            "--repo",
            str(repo),
            "--github-output",
            str(out_file),
            *extra_args,
        ],
        check=check,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
    )
    kv: dict[str, str] = {}
    if out_file.is_file():
        for line in out_file.read_text(encoding="utf-8").splitlines():
            if "=" in line:
                k, v = line.split("=", 1)
                kv[k] = v
    return proc, kv


class VersionValidationTest(unittest.TestCase):
    def test_validate_release_version_accepts_stable_and_explicit_prerelease(self) -> None:
        self.assertEqual(mod.validate_release_version("0.3.6"), ("0.3.6", False))
        self.assertEqual(mod.validate_release_version("1.0.0"), ("1.0.0", False))
        self.assertEqual(mod.validate_release_version("0.3.6-alpha.1"), ("0.3.6-alpha.1", True))
        self.assertEqual(mod.validate_release_version("0.3.6-beta.1"), ("0.3.6-beta.1", True))
        self.assertEqual(mod.validate_release_version("0.3.6-rc.2"), ("0.3.6-rc.2", True))
        self.assertEqual(mod.validate_release_version("0.3.6-hotfix-1"), ("0.3.6-hotfix-1", True))

    def test_validate_release_version_rejects_preview_naming(self) -> None:
        forbidden = [
            "0.3.6-preview",
            "0.3.6-preview.1",
            "0.3.6-preview.20261214.600",
            "0.3.6-rc.1.preview.20261214.600",
            "0.3.6-preview-1",
            "0.3.6-PREVIEW.1",
        ]
        for ver in forbidden:
            with self.subTest(ver=ver):
                with self.assertRaisesRegex(ValueError, "preview"):
                    mod.validate_release_version(ver)

    def test_validate_release_version_rejects_invalid_semver_and_leading_v(self) -> None:
        invalid = [
            "",
            "v0.3.6",
            "V0.3.6-beta.1",
            "0.3",
            "0.3.01",
            "0.3.6-beta.01",
            "0.3.6-",
            "0.3.6-beta.",
            "0.3.6+build.1",
            "not-a-version",
        ]
        for ver in invalid:
            with self.subTest(ver=ver):
                with self.assertRaises(ValueError):
                    mod.validate_release_version(ver)

    def test_is_release_tag_distinguishes_formal_and_preview_tags(self) -> None:
        self.assertTrue(mod.is_release_tag("v0.3.6"))
        self.assertTrue(mod.is_release_tag("v0.3.6-alpha.1"))
        self.assertTrue(mod.is_release_tag("v0.3.6-beta.1"))
        self.assertTrue(mod.is_release_tag("v0.3.6-rc.1"))
        self.assertFalse(mod.is_release_tag("v0.3.6-preview"))
        self.assertFalse(mod.is_release_tag("v0.3.6-preview.20261214.600"))
        self.assertFalse(mod.is_release_tag("v0.3.6-rc.1.preview.20261214.600"))
        self.assertFalse(mod.is_release_tag("0.3.6"))
        self.assertFalse(mod.is_release_tag("notes-v1"))

    def test_extract_commit_from_body_and_find_last_release(self) -> None:
        sha_old = "a" * 40
        sha_new = "b" * 40
        self.assertEqual(
            mod.extract_commit_from_body(f"body\n<!-- petitmeow-commit: {sha_old.upper()} -->\n"),
            sha_old,
        )
        self.assertIsNone(mod.extract_commit_from_body("<!-- petitmeow-commit: deadbeef -->"))

        releases = [
            {
                "tag_name": "v0.3.6-beta.1",
                "draft": True,
                "prerelease": True,
                "published_at": "2026-12-14T03:00:00Z",
                "body": f"<!-- petitmeow-commit: {'c' * 40} -->",
            },
            {
                "tag_name": "v0.3.5-beta.2",
                "draft": False,
                "prerelease": True,
                "published_at": "2026-12-12T03:00:00Z",
                "body": f"<!-- petitmeow-commit: {sha_old} -->",
            },
            {
                "tag_name": "v0.3.5",
                "draft": False,
                "prerelease": False,
                "published_at": "2026-12-13T03:00:00Z",
                "body": "stable release without marker",
            },
        ]
        tag, sha, is_pre = mod.find_last_release_commit(
            releases,
            resolve_tag_sha=lambda t: sha_new if t == "v0.3.5" else None,
        )
        self.assertEqual(tag, "v0.3.5")
        self.assertEqual(sha, sha_new)
        self.assertFalse(is_pre)

    def test_version_code_offset_floor(self) -> None:
        self.assertGreaterEqual(mod.VERSION_CODE_OFFSET, 560)


class VersionDrivenReleaseWorkflowTest(unittest.TestCase):
    def test_ordinary_commit_and_manifest_hash_only_update_are_skipped(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            _init_git_repo(root)
            sha1 = _git_commit_files(
                root,
                {
                    "resource/manifest.json": _manifest_json("0.3.5", "hash1"),
                    "resource/interface.json": _interface_json("0.3.5"),
                },
                "chore(release): prepare v0.3.5",
            )
            subprocess.run(["git", "tag", "v0.3.5", sha1], cwd=str(root), check=True, capture_output=True)

            releases_file = root / "releases.json"
            releases_file.write_text(
                json.dumps(
                    [
                        {
                            "tag_name": "v0.3.5",
                            "draft": False,
                            "prerelease": False,
                            "published_at": "2026-12-13T00:00:00Z",
                            "body": f"<!-- petitmeow-commit: {sha1} -->",
                        }
                    ]
                ),
                encoding="utf-8",
            )

            # 1) 普通业务代码改动：版本号未变 -> 跳过
            sha2 = _git_commit_files(root, {"app/src/main/App.kt": "class App\n"}, "feat(app): ordinary code change")
            _, kv_code = _run_script(
                root,
                "--event",
                "push",
                "--base-sha",
                sha1,
                "--releases-json",
                str(releases_file),
            )
            self.assertEqual(kv_code["version_changed"], "false")
            self.assertEqual(kv_code["already_published"], "true")
            self.assertEqual(kv_code["should_build"], "false")
            self.assertEqual(kv_code["should_publish"], "false")

            # 2) 仅改 manifest.json 模型哈希不改版本号 -> 跳过（即使未发布该版本也因 version_changed=false 跳过）
            _git_commit_files(
                root,
                {"resource/manifest.json": _manifest_json("0.3.5", "hash2")},
                "chore(model): update det.onnx sha256",
            )
            empty_releases = root / "empty_releases.json"
            empty_releases.write_text("[]", encoding="utf-8")
            # 模拟即使本地无对应 tag，只要本次 push 未改版本号也跳过
            subprocess.run(["git", "tag", "-d", "v0.3.5"], cwd=str(root), check=True, capture_output=True)
            _, kv_hash = _run_script(
                root,
                "--event",
                "push",
                "--base-sha",
                sha2,
                "--releases-json",
                str(empty_releases),
            )
            self.assertEqual(kv_hash["version_changed"], "false")
            self.assertEqual(kv_hash["already_published"], "false")
            self.assertEqual(kv_hash["should_build"], "false")
            self.assertEqual(kv_hash["should_publish"], "false")

    def test_manifest_and_interface_mismatch_fails_and_sync_recovers(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            _init_git_repo(root)
            sha1 = _git_commit_files(
                root,
                {
                    "resource/manifest.json": _manifest_json("0.3.5"),
                    "resource/interface.json": _interface_json("0.3.5"),
                },
                "chore: base 0.3.5",
            )
            subprocess.run(["git", "tag", "v0.3.5", sha1], cwd=str(root), check=True, capture_output=True)

            # 仅改 manifest.json 忘改 interface.json -> 报错退出码 1
            sha2 = _git_commit_files(
                root,
                {"resource/manifest.json": _manifest_json("0.3.6-beta.1")},
                "chore: forget interface version",
            )
            proc, _ = _run_script(root, "--event", "push", "--base-sha", sha1, check=False)
            self.assertNotEqual(proc.returncode, 0)
            self.assertIn("不一致", proc.stderr)

            # 补齐 interface.json 到 0.3.6-beta.1 -> 识别版本变更并触发预发布版
            _git_commit_files(
                root,
                {"resource/interface.json": _interface_json("0.3.6-beta.1")},
                "chore: sync interface version to 0.3.6-beta.1",
            )
            _, kv_sync = _run_script(root, "--event", "push", "--base-sha", sha2)
            self.assertEqual(kv_sync["version_changed"], "true")
            self.assertEqual(kv_sync["should_build"], "true")
            self.assertEqual(kv_sync["should_publish"], "true")
            self.assertEqual(kv_sync["release_version"], "0.3.6-beta.1")
            self.assertEqual(kv_sync["release_tag"], "v0.3.6-beta.1")
            self.assertEqual(kv_sync["is_prerelease"], "true")

    def test_bump_to_new_prerelease_and_stable_versions(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            _init_git_repo(root)
            sha1 = _git_commit_files(
                root,
                {
                    "resource/manifest.json": _manifest_json("0.3.5"),
                    "resource/interface.json": _interface_json("0.3.5"),
                },
                "chore(release): prepare v0.3.5",
            )
            subprocess.run(["git", "tag", "v0.3.5", sha1], cwd=str(root), check=True, capture_output=True)

            # 1) 更新为新预发布版 0.3.6-beta.1（包含多提交推送场景：bump + 后续代码提交一起 push）
            _git_commit_files(
                root,
                {
                    "resource/manifest.json": _manifest_json("0.3.6-beta.1"),
                    "resource/interface.json": _interface_json("0.3.6-beta.1"),
                },
                "chore(release): bump to 0.3.6-beta.1",
            )
            sha2 = _git_commit_files(root, {"app/src/main/Feature.kt": "object Feature\n"}, "feat: new feature")
            _, kv_beta = _run_script(root, "--event", "push", "--base-sha", sha1)
            self.assertEqual(kv_beta["should_build"], "true")
            self.assertEqual(kv_beta["should_publish"], "true")
            self.assertEqual(kv_beta["release_version"], "0.3.6-beta.1")
            self.assertEqual(kv_beta["release_tag"], "v0.3.6-beta.1")
            self.assertEqual(kv_beta["is_prerelease"], "true")
            self.assertNotIn("preview", kv_beta["release_tag"].lower())

            # 2) 更新为新正式版 0.3.6 -> is_prerelease=false
            _git_commit_files(
                root,
                {
                    "resource/manifest.json": _manifest_json("0.3.6"),
                    "resource/interface.json": _interface_json("0.3.6"),
                },
                "chore(release): bump to 0.3.6",
            )
            _, kv_stable = _run_script(root, "--event", "push", "--base-sha", sha2)
            self.assertEqual(kv_stable["should_build"], "true")
            self.assertEqual(kv_stable["should_publish"], "true")
            self.assertEqual(kv_stable["release_version"], "0.3.6")
            self.assertEqual(kv_stable["release_tag"], "v0.3.6")
            self.assertEqual(kv_stable["is_prerelease"], "false")

    def test_duplicate_published_version_and_head_tag_are_skipped(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            _init_git_repo(root)
            sha1 = _git_commit_files(
                root,
                {
                    "resource/manifest.json": _manifest_json("0.3.5"),
                    "resource/interface.json": _interface_json("0.3.5"),
                },
                "chore: 0.3.5",
            )
            subprocess.run(["git", "tag", "v0.3.5", sha1], cwd=str(root), check=True, capture_output=True)

            # 1) 改到 GitHub releases.json 里已发布的版本（即使本地无该 tag）-> 跳过
            sha2 = _git_commit_files(
                root,
                {
                    "resource/manifest.json": _manifest_json("0.3.6-beta.1"),
                    "resource/interface.json": _interface_json("0.3.6-beta.1"),
                },
                "chore: bump to 0.3.6-beta.1",
            )
            releases_file = root / "releases.json"
            releases_file.write_text(
                json.dumps(
                    [
                        {
                            "tag_name": "v0.3.6-beta.1",
                            "draft": False,
                            "prerelease": True,
                            "published_at": "2026-12-14T00:00:00Z",
                            "body": f"<!-- petitmeow-commit: {sha2} -->",
                        }
                    ]
                ),
                encoding="utf-8",
            )
            _, kv_dup_rel = _run_script(
                root,
                "--event",
                "push",
                "--base-sha",
                sha1,
                "--releases-json",
                str(releases_file),
            )
            self.assertEqual(kv_dup_rel["already_published"], "true")
            self.assertEqual(kv_dup_rel["should_build"], "false")
            self.assertEqual(kv_dup_rel["should_publish"], "false")

            # 2) 草稿 Release 不算已发布 -> 仍触发
            releases_file.write_text(
                json.dumps(
                    [
                        {
                            "tag_name": "v0.3.6-beta.1",
                            "draft": True,
                            "prerelease": True,
                            "published_at": "",
                        }
                    ]
                ),
                encoding="utf-8",
            )
            _, kv_draft = _run_script(
                root,
                "--event",
                "push",
                "--base-sha",
                sha1,
                "--releases-json",
                str(releases_file),
            )
            self.assertEqual(kv_draft["already_published"], "false")
            self.assertEqual(kv_draft["should_build"], "true")
            self.assertEqual(kv_draft["should_publish"], "true")

            # 3) HEAD 已被打上正式发布 Tag（由 release.yml 接管）-> 跳过
            sha3 = _git_commit_files(
                root,
                {
                    "resource/manifest.json": _manifest_json("0.3.6"),
                    "resource/interface.json": _interface_json("0.3.6"),
                },
                "chore(release): prepare v0.3.6",
            )
            subprocess.run(["git", "tag", "v0.3.6", sha3], cwd=str(root), check=True, capture_output=True)
            _, kv_head_tag = _run_script(root, "--event", "push", "--base-sha", sha2)
            self.assertEqual(kv_head_tag["head_release_tag"], "v0.3.6")
            self.assertEqual(kv_head_tag["skip_for_release_tag"], "true")
            self.assertEqual(kv_head_tag["already_published"], "true")
            self.assertEqual(kv_head_tag["should_build"], "false")
            self.assertEqual(kv_head_tag["should_publish"], "false")

    def test_rejects_preview_version_in_repo_files(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            _init_git_repo(root)
            _git_commit_files(
                root,
                {
                    "resource/manifest.json": _manifest_json("0.3.6-preview.20261214.600"),
                    "resource/interface.json": _interface_json("0.3.6-preview.20261214.600"),
                },
                "chore: forbidden preview version",
            )
            proc, _ = _run_script(root, "--event", "push", check=False)
            self.assertNotEqual(proc.returncode, 0)
            self.assertIn("preview", proc.stderr)

    def test_workflow_dispatch_modes(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            _init_git_repo(root)
            sha1 = _git_commit_files(
                root,
                {
                    "resource/manifest.json": _manifest_json("0.3.6-rc.1"),
                    "resource/interface.json": _interface_json("0.3.6-rc.1"),
                },
                "chore: prepare 0.3.6-rc.1",
            )
            # 后续有一次普通提交，HEAD~1 与 HEAD 版本号相同
            _git_commit_files(root, {"app/src/main/Fix.kt": "object Fix\n"}, "fix: build fix")

            # 1) workflow_dispatch 面对尚未发布的 0.3.6-rc.1：即使 HEAD~1 版本相同也应触发
            _, kv_manual = _run_script(root, "--event", "workflow_dispatch")
            self.assertEqual(kv_manual["should_build"], "true")
            self.assertEqual(kv_manual["should_publish"], "true")
            self.assertEqual(kv_manual["release_tag"], "v0.3.6-rc.1")
            self.assertEqual(kv_manual["is_prerelease"], "true")

            # 2) --dry-run：不构建不发版
            _, kv_dry = _run_script(root, "--event", "workflow_dispatch", "--dry-run")
            self.assertEqual(kv_dry["should_build"], "false")
            self.assertEqual(kv_dry["should_publish"], "false")

            # 3) 打上 v0.3.6-rc.1 Tag 后，普通 workflow_dispatch 跳过，--force 覆盖发布，--no-publish 仅构建不发版
            subprocess.run(["git", "tag", "v0.3.6-rc.1", sha1], cwd=str(root), check=True, capture_output=True)

            _, kv_skip = _run_script(root, "--event", "workflow_dispatch")
            self.assertEqual(kv_skip["already_published"], "true")
            self.assertEqual(kv_skip["should_build"], "false")
            self.assertEqual(kv_skip["should_publish"], "false")

            _, kv_force = _run_script(root, "--event", "workflow_dispatch", "--force")
            self.assertEqual(kv_force["should_build"], "true")
            self.assertEqual(kv_force["should_publish"], "true")
            self.assertEqual(kv_force["release_tag"], "v0.3.6-rc.1")

            _, kv_no_pub = _run_script(root, "--event", "workflow_dispatch", "--no-publish")
            self.assertEqual(kv_no_pub["should_build"], "true")
            self.assertEqual(kv_no_pub["should_publish"], "false")

    def test_zero_sha_initial_multi_commit_push_triggers_unpublished_and_skips_published(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            _init_git_repo(root)
            sha1 = _git_commit_files(
                root,
                {
                    "resource/manifest.json": _manifest_json("0.3.5"),
                    "resource/interface.json": _interface_json("0.3.5"),
                },
                "chore(release): prepare v0.3.5",
            )
            subprocess.run(["git", "tag", "v0.3.5", sha1], cwd=str(root), check=True, capture_output=True)
            sha2 = _git_commit_files(
                root,
                {
                    "resource/manifest.json": _manifest_json("0.3.6-beta.1"),
                    "resource/interface.json": _interface_json("0.3.6-beta.1"),
                },
                "chore(release): bump to 0.3.6-beta.1",
            )
            _git_commit_files(root, {"docs/zh/dev/note.md": "note\n"}, "docs: update note")

            # 1) 首次推送多提交分支（github.event.before == ZERO_SHA）：不应回退 HEAD~1 误跳过未发布的新版本
            _, kv_new = _run_script(root, "--event", "push", "--base-sha", mod.ZERO_SHA)
            self.assertEqual(kv_new["version_changed"], "true")
            self.assertEqual(kv_new["already_published"], "false")
            self.assertEqual(kv_new["should_build"], "true")
            self.assertEqual(kv_new["should_publish"], "true")
            self.assertEqual(kv_new["release_tag"], "v0.3.6-beta.1")
            self.assertEqual(kv_new["is_prerelease"], "true")

            # 2) 若当前版本已打 Tag，即使 ZERO_SHA 仍被 already_published 稳稳拦截不误发
            subprocess.run(["git", "tag", "v0.3.6-beta.1", sha2], cwd=str(root), check=True, capture_output=True)
            _, kv_tagged = _run_script(root, "--event", "push", "--base-sha", mod.ZERO_SHA)
            self.assertEqual(kv_tagged["version_changed"], "true")
            self.assertEqual(kv_tagged["already_published"], "true")
            self.assertEqual(kv_tagged["should_build"], "false")
            self.assertEqual(kv_tagged["should_publish"], "false")


class WorkflowHardeningGuardrailTest(unittest.TestCase):
    """校验核心 CI/发布工作流的签名门禁、版本驱动边界与单测覆盖配置。"""

    def setUp(self) -> None:
        self.workflows_dir = Path(__file__).resolve().parent.parent / ".github" / "workflows"

    def _load_yaml(self, filename: str) -> dict | None:
        try:
            import yaml  # type: ignore[import-not-found]
        except ImportError:
            return None
        return yaml.safe_load((self.workflows_dir / filename).read_text(encoding="utf-8"))

    def test_release_and_ci_workflows_block_ephemeral_release_signing(self) -> None:
        release_text = (self.workflows_dir / "release.yml").read_text(encoding="utf-8")
        ci_text = (self.workflows_dir / "ci.yml").read_text(encoding="utf-8")
        reusable_text = (self.workflows_dir / "_build-and-check.yml").read_text(encoding="utf-8")

        self.assertIn("allow_ephemeral_signing: false", release_text)
        self.assertIn('SIGNING_MODE}" != "release"', release_text)
        self.assertIn("needs.build.outputs.signing_mode == 'release'", release_text)

        # 版本驱动 CI 保持仅在版本文件变更时触发，且发布路径同样封堵临时签名
        self.assertIn("resource/manifest.json", ci_text)
        self.assertIn("resource/interface.json", ci_text)
        self.assertNotIn("-preview", ci_text)
        self.assertIn('SIGNING_MODE}" != "release"', ci_text)
        self.assertIn("needs.prepare.outputs.should_publish != 'true'", ci_text)
        self.assertIn("needs.build-and-check.outputs.signing_mode == 'release'", ci_text)

        # 可复用工作流默认关闭临时签名，并通过 build-tools/*/apksigner 强制验签
        self.assertIn("${ANDROID_HOME}/build-tools/*/apksigner", reusable_text)
        self.assertIn('verify --print-certs "ci-dist/${apk_name}"', reusable_text)
        self.assertIn("CN=PetitMeow CI", reusable_text)

    def test_reusable_workflow_unit_tests_cover_core_and_build_logic_and_callers_match_inputs(self) -> None:
        reusable_text = (self.workflows_dir / "_build-and-check.yml").read_text(encoding="utf-8")
        self.assertIn("./gradlew -p build-logic :convention:test", reusable_text)
        self.assertIn("./gradlew :app:testDebugUnitTest :core:testDebugUnitTest", reusable_text)
        self.assertIn("core/build/reports/tests/testDebugUnitTest/", reusable_text)
        self.assertIn("build-logic/convention/build/reports/tests/test/", reusable_text)

        reusable_doc = self._load_yaml("_build-and-check.yml")
        if reusable_doc is None:
            return
        on_section = reusable_doc.get("on") or reusable_doc.get(True) or {}
        declared_inputs = set((on_section.get("workflow_call") or {}).get("inputs", {}).keys())
        self.assertEqual(
            (on_section.get("workflow_call") or {}).get("inputs", {}).get("allow_ephemeral_signing", {}).get("default"),
            False,
        )

        for caller_name in ("pr-check.yml", "ci.yml", "release.yml"):
            caller_doc = self._load_yaml(caller_name)
            assert caller_doc is not None
            for job_id, job in (caller_doc.get("jobs") or {}).items():
                if not isinstance(job, dict):
                    continue
                if job.get("uses") != "./.github/workflows/_build-and-check.yml":
                    continue
                passed = set((job.get("with") or {}).keys())
                unknown = passed - declared_inputs
                self.assertFalse(unknown, f"{caller_name} job '{job_id}' passes unknown inputs: {sorted(unknown)}")
                if caller_name == "release.yml":
                    self.assertIs((job.get("with") or {}).get("allow_ephemeral_signing"), False)

    def test_release_workflow_omits_nomodel_apk_and_ships_fp32_extension_pack(self) -> None:
        reusable_text = (self.workflows_dir / "_build-and-check.yml").read_text(encoding="utf-8")
        release_text = (self.workflows_dir / "release.yml").read_text(encoding="utf-8")
        ci_text = (self.workflows_dir / "ci.yml").read_text(encoding="utf-8")

        pack_script_text = (self.workflows_dir.parents[1] / "scripts" / "build-resource-pack.ps1").read_text(encoding="utf-8")

        self.assertIn('"-PbundleModels=${BUNDLE_MODELS}"', reusable_text)
        self.assertIn('if [[ "${label}" != *-nomodel ]]; then', reusable_text)
        self.assertIn("PetitMeow-${RESOLVED_VERSION}-${label}.apk", reusable_text)
        self.assertIn("-AllReleasePacks -OutDir ci-dist", reusable_text)
        self.assertIn("-AllReleasePacks -VerifyOnly", reusable_text)
        self.assertIn('Invoke-ResourceOrHotfixPack -Mode "models-fp32"', pack_script_text)
        self.assertIn("scripts/test_convert_ocr_fp16.py", reusable_text)

        self.assertNotIn("arm64-nomodel", release_text)
        self.assertNotIn("arm64-nomodel", ci_text)
        self.assertIn("PetitMeow-models-fp32-v${MANIFEST_VER}.zip", release_text)
        self.assertIn("手动解压合并至应用数据目录", release_text)

        reusable_doc = self._load_yaml("_build-and-check.yml")
        release_doc = self._load_yaml("release.yml")
        ci_doc = self._load_yaml("ci.yml")
        if reusable_doc is None or release_doc is None or ci_doc is None:
            return
        on_section = reusable_doc.get("on") or reusable_doc.get(True) or {}
        inputs_cfg = (on_section.get("workflow_call") or {}).get("inputs", {})
        self.assertIs(inputs_cfg.get("bundle_models", {}).get("default"), True)

        for doc, job_key in ((release_doc, "build"), (ci_doc, "build-and-check")):
            matrix_inc = doc["jobs"][job_key]["strategy"]["matrix"]["include"]
            nomodel_legs = [item for item in matrix_inc if item.get("bundle_models") is False]
            self.assertEqual(len(nomodel_legs), 0)


if __name__ == "__main__":
    unittest.main(verbosity=2)
