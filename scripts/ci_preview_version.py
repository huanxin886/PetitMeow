#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""CI 版本驱动发版判定工具：基于 manifest.json 与 interface.json 的显式 SemVer 版本决定是否构建与发布。

供 `.github/workflows/ci.yml` 调用，也支持本地离线单测。
核心规则：
- 仅读取 `resource/manifest.json` 与 `resource/interface.json` 的 `version` 字段并强制要求两者完全一致；
- 严格校验 SemVer 2.0.0 格式（禁止前导 `v`，禁止生成或接受任何 `-preview` / `.preview.` 命名）；
- 直接以 `<version>` 与 `v<version>` 作为产物/Tag/Release 命名，按是否含 `-<prerelease>` 自动判定 `is_prerelease`；
- 普通提交或仅改 `manifest.json` 其他字段（如模型哈希）未改版本号，或 `v<version>` 已在 Git Tag / GitHub Release 中发布，
  或 `HEAD` 已直接绑定发布 Tag（由 `release.yml` 接管）时，均干净跳过（`should_build=false`, `should_publish=false`）。
"""
from __future__ import annotations

import argparse
import json
import os
import re
import subprocess
import sys
from pathlib import Path
from typing import Any

COMMIT_MARKER_RE = re.compile(r"<!--\s*petitmeow-commit:\s*([0-9a-fA-F]{40})\s*-->")
# 严格 SemVer 2.0.0（不含前导 v、不含 +build 元数据），要求数字段无前导零
SEMVER_VERSION_RE = re.compile(
    r"^(0|[1-9]\d*)\.(0|[1-9]\d*)\.(0|[1-9]\d*)"
    r"(?:-((?:0|[1-9]\d*|\d*[A-Za-z-][0-9A-Za-z-]*)"
    r"(?:\.(?:0|[1-9]\d*|\d*[A-Za-z-][0-9A-Za-z-]*))*))?$"
)
# 用于解析历史 Git Tag（允许带前导 v，兼容识别旧预览 tag）
TAG_SEMVER_RE = re.compile(r"^v?(\d+)\.(\d+)\.(\d+)(?:-([0-9A-Za-z.-]+))?$")
PREVIEW_IDENT_RE = re.compile(r"(?:^|[.-])preview(?:$|[.-])", re.IGNORECASE)
HEX_SHA_RE = re.compile(r"^[0-9a-fA-F]{40}$")
ZERO_SHA = "0" * 40

# 历史压平为全新孤儿初始提交后的单调递增偏移量，保证 versionCode 严格高于已发布的 554。
# 须与 build-logic/.../GitVersion.kt 及 .github/workflows/_build-and-check.yml 保持一致。
VERSION_CODE_OFFSET = 560

MANIFEST_REL_PATH = "resource/manifest.json"
INTERFACE_REL_PATH = "resource/interface.json"


def parse_semver_tuple(raw: str) -> tuple[int, int, int, str] | None:
    """严格解析不含前导 `v` 的 SemVer 2.0.0 版本号，返回 `(major, minor, patch, prerelease)`。"""
    m = SEMVER_VERSION_RE.match(raw.strip())
    if not m:
        return None
    return int(m.group(1)), int(m.group(2)), int(m.group(3)), m.group(4) or ""


def is_preview_tag(tag: str) -> bool:
    """判断版本串或 Tag 的预发布段是否包含被禁用的 `preview` 标识。"""
    m = TAG_SEMVER_RE.match(tag.strip())
    if not m:
        return False
    pre = m.group(4) or ""
    return bool(pre and PREVIEW_IDENT_RE.search(pre))


def is_release_tag(tag: str) -> bool:
    """判断 tag 是否为合法的 SemVer 2.0.0 发布标签（带前导 `v`，排除 `preview`）。"""
    t = tag.strip()
    if not t.startswith("v"):
        return False
    body = t[1:]
    return parse_semver_tuple(body) is not None and not is_preview_tag(t)


def validate_release_version(raw: str, *, source: str = "version") -> tuple[str, bool]:
    """校验待发布的显式版本号，返回 `(normalized_version, is_prerelease)`。

    非法格式、带前导 `v` 或包含 `preview` 预发布标识时抛出 `ValueError`。
    """
    version = raw.strip()
    if not version:
        raise ValueError(f"{source} 不能为空")
    if version.startswith(("v", "V")):
        raise ValueError(
            f"{source} ({version!r}) 不得包含前导 'v'，请直接填写 SemVer 2.0.0 版本号（如 0.3.6 或 0.3.6-beta.1）"
        )
    parsed = parse_semver_tuple(version)
    if parsed is None:
        raise ValueError(
            f"{source} ({version!r}) 不是合法的 SemVer 2.0.0 版本号（示例：0.3.6、0.3.6-alpha.1、0.3.6-beta.1、0.3.6-rc.1）"
        )
    pre = parsed[3]
    if pre and PREVIEW_IDENT_RE.search(pre):
        raise ValueError(
            f"{source} ({version!r}) 禁止使用 preview 命名，请改为显式 SemVer 版本号（如 0.3.6-beta.1 或 0.3.6）"
        )
    return version, bool(pre)


def extract_commit_from_body(body: str | None) -> str | None:
    if not body:
        return None
    m = COMMIT_MARKER_RE.search(body)
    return m.group(1).lower() if m else None


def find_last_release_commit(
    releases: list[dict[str, Any]],
    resolve_tag_sha: Any = None,
) -> tuple[str | None, str | None, bool]:
    """返回最近一次非草稿发布（正式版或预发布版）的 `(tag_name, commit_sha, is_prerelease)`。"""
    candidates = [r for r in releases if isinstance(r, dict) and not r.get("draft", False)]
    candidates.sort(
        key=lambda r: (str(r.get("published_at") or ""), str(r.get("created_at") or "")),
        reverse=True,
    )
    for rel in candidates:
        tag = str(rel.get("tag_name") or "").strip()
        if not tag:
            continue
        is_pre = bool(rel.get("prerelease", False))
        sha = extract_commit_from_body(rel.get("body"))
        if not sha and resolve_tag_sha is not None:
            resolved = resolve_tag_sha(tag)
            if resolved and HEX_SHA_RE.match(resolved):
                sha = resolved.lower()
        if not sha:
            tc = str(rel.get("target_commitish") or "").strip()
            if HEX_SHA_RE.match(tc):
                sha = tc.lower()
        return tag, sha, is_pre
    return None, None, False


def _git(repo: Path, *args: str, check: bool = True) -> str:
    res = subprocess.run(
        ["git", *args],
        cwd=str(repo),
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
    )
    if check and res.returncode != 0:
        raise RuntimeError(f"git {' '.join(args)} failed ({res.returncode}): {res.stderr.strip()}")
    return res.stdout.strip()


def _commit_exists(repo: Path, ref: str) -> bool:
    if not ref or ref == ZERO_SHA:
        return False
    res = subprocess.run(
        ["git", "rev-parse", "--verify", "--quiet", f"{ref}^{{commit}}"],
        cwd=str(repo),
        capture_output=True,
        text=True,
    )
    return res.returncode == 0


def read_json_version(path: Path) -> str:
    """读取 JSON 文件顶层 `version` 字段；缺失、非字符串或 JSON 非法时抛出 `ValueError`。"""
    if not path.is_file():
        raise ValueError(f"缺少版本声明文件：{path}")
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
    except Exception as exc:
        raise ValueError(f"无法解析 JSON 文件 {path}：{exc}") from exc
    if not isinstance(data, dict):
        raise ValueError(f"JSON 根节点必须是对象：{path}")
    raw = data.get("version")
    if not isinstance(raw, str) or not raw.strip():
        raise ValueError(f"{path} 缺少有效的字符串 version 字段")
    return raw.strip()


def read_validated_repo_versions(repo: Path) -> tuple[str, str, bool]:
    """读取并强校验 `resource/manifest.json` 与 `resource/interface.json` 版本号一致性。

    返回 `(release_version, interface_version, is_prerelease)`。
    """
    manifest_ver = read_json_version(repo / MANIFEST_REL_PATH)
    interface_ver = read_json_version(repo / INTERFACE_REL_PATH)
    if manifest_ver != interface_ver:
        raise ValueError(
            f"{MANIFEST_REL_PATH} version ({manifest_ver}) 与 {INTERFACE_REL_PATH} version ({interface_ver}) 不一致，"
            "请同步更新两个文件的 version 字段后再触发构建与发版"
        )
    normalized, is_prerelease = validate_release_version(manifest_ver, source=MANIFEST_REL_PATH)
    return normalized, interface_ver, is_prerelease


def read_version_at_ref(repo: Path, ref: str, rel_path: str) -> str | None:
    """读取指定 Git 提交处的 JSON 文件 `version` 字段；文件不存在或解析失败时返回 `None`。"""
    res = subprocess.run(
        ["git", "show", f"{ref}:{rel_path}"],
        cwd=str(repo),
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
    )
    if res.returncode != 0:
        return None
    try:
        data = json.loads(res.stdout)
    except Exception:
        return None
    if not isinstance(data, dict):
        return None
    raw = data.get("version")
    return raw.strip() if isinstance(raw, str) and raw.strip() else None


def resolve_base_ref(repo: Path, base_sha: str) -> str | None:
    """确定 push 事件的版本变更对比基线提交。

    - `ZERO_SHA`（GitHub 首次推送新分支时的 `github.event.before`）表示此前无基线，返回 `None`
      （`version_changed=True`，仍受 `already_published` / `head_release_tag` 拦截防重）；
    - 显式传入非零 `base_sha` 且本地可达时使用该提交；
    - 省略 `--base-sha`（本地运行）或非零 `base_sha` 本地仍不可达时回退 `HEAD~1`。
    """
    candidate = base_sha.strip()
    if candidate == ZERO_SHA:
        return None
    if candidate and _commit_exists(repo, candidate):
        return _git(repo, "rev-parse", f"{candidate}^{{commit}}").lower()
    if _commit_exists(repo, "HEAD~1"):
        return _git(repo, "rev-parse", "HEAD~1^{commit}").lower()
    return None


def detect_version_change(
    repo: Path,
    current_version: str,
    base_ref: str | None,
) -> tuple[bool, str | None, str | None]:
    """比较 `base_ref` 与当前版本，返回 `(version_changed, base_manifest_version, base_interface_version)`。

    同时检查两个文件：即使前一次提交忘改 `interface.json` 导致失败，补齐提交也会被识别为版本变更。
    """
    if not base_ref:
        return True, None, None
    base_manifest = read_version_at_ref(repo, base_ref, MANIFEST_REL_PATH)
    base_interface = read_version_at_ref(repo, base_ref, INTERFACE_REL_PATH)
    changed = (base_manifest != current_version) or (base_interface != current_version)
    return changed, base_manifest, base_interface


def find_head_release_tag(repo: Path) -> str | None:
    """返回直接指向当前 HEAD 的正式/预发布 SemVer 标签（排除 `preview`），若无则返回 `None`。"""
    raw = _git(repo, "tag", "--points-at", "HEAD", check=False)
    candidates = [t.strip() for t in raw.splitlines() if is_release_tag(t)]
    if not candidates:
        return None

    def sort_key(tag: str) -> tuple[int, int, int, int, str]:
        parsed = parse_semver_tuple(tag[1:])
        assert parsed is not None
        major, minor, patch, pre = parsed
        # 同核心版本下正式版优先于预发布版
        return (major, minor, patch, 1 if not pre else 0, tag)

    candidates.sort(key=sort_key, reverse=True)
    return candidates[0]


def build_changelog(repo: Path, last_sha: str | None, head_sha: str, limit: int = 60) -> tuple[str, int]:
    """生成上次发布到 HEAD 的提交清单（Markdown 列表）及总提交数。"""
    has_ancestor = False
    if last_sha and HEX_SHA_RE.match(last_sha):
        chk = subprocess.run(
            ["git", "merge-base", "--is-ancestor", last_sha, head_sha],
            cwd=str(repo),
            capture_output=True,
        )
        has_ancestor = chk.returncode == 0

    if has_ancestor and last_sha != head_sha:
        rev_range = f"{last_sha}..{head_sha}"
        total = int(_git(repo, "rev-list", "--count", "--no-merges", rev_range) or "0")
        lines = _git(
            repo,
            "log",
            "--no-merges",
            f"-n{limit}",
            "--pretty=format:- %s (`%h`)",
            rev_range,
        ).splitlines()
        if not lines:
            total = int(_git(repo, "rev-list", "--count", rev_range) or "0")
            lines = _git(repo, "log", f"-n{limit}", "--pretty=format:- %s (`%h`)", rev_range).splitlines()
        if total > len(lines):
            lines.append(f"- ……其余 {total - len(lines)} 条提交请查看完整 Compare 对比")
        return ("\n".join(lines) if lines else "- （强制触发重建，无新增提交）"), total

    if last_sha == head_sha:
        return "- （强制触发重建，距上次发布无新增提交）", 0

    lines = _git(repo, "log", "--no-merges", "-n15", "--pretty=format:- %s (`%h`)", head_sha).splitlines()
    return ("\n".join(lines) if lines else f"- 初始发布 (`{head_sha[:7]}`)"), len(lines)


def write_github_output(path: Path, values: dict[str, str]) -> None:
    with path.open("a", encoding="utf-8", newline="\n") as f:
        for k, v in values.items():
            if "\n" in v:
                delim = "__PETITMEOW_EOF__"
                f.write(f"{k}<<{delim}\n{v}\n{delim}\n")
            else:
                f.write(f"{k}={v}\n")


def main(argv: list[str] | None = None) -> int:
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    if hasattr(sys.stderr, "reconfigure"):
        sys.stderr.reconfigure(encoding="utf-8", errors="replace")

    parser = argparse.ArgumentParser(
        description="基于 resource/manifest.json 与 resource/interface.json 的版本驱动 CI 发版判定"
    )
    parser.add_argument("--repo", default=".", help="Git 仓库根目录")
    parser.add_argument("--releases-json", default="", help="GitHub Releases API JSON 文件路径（为空视为无历史发布）")
    parser.add_argument(
        "--event",
        default="",
        help="触发事件名（push / workflow_dispatch；默认读取 GITHUB_EVENT_NAME，为空时按 push 处理）",
    )
    parser.add_argument(
        "--base-sha",
        default="",
        help="push 事件的变更前提交 SHA（如 github.event.before；为空或全零时回退 HEAD~1）",
    )
    parser.add_argument("--force", action="store_true", help="即使目标版本已发布或未变更也强制构建与发布")
    parser.add_argument("--no-publish", action="store_true", help="仅手动构建校验，不发布 GitHub Release")
    parser.add_argument("--dry-run", action="store_true", help="仅校验版本号与发版判定，不触发构建与发布")
    parser.add_argument("--github-output", default=os.environ.get("GITHUB_OUTPUT", ""))
    parser.add_argument("--changelog-out", default="", help="将简易提交清单写入该文件（可选）")
    args = parser.parse_args(argv)

    repo = Path(args.repo).resolve()
    event = (args.event or os.environ.get("GITHUB_EVENT_NAME") or "push").strip() or "push"

    try:
        release_version, interface_version, is_prerelease = read_validated_repo_versions(repo)
    except ValueError as exc:
        print(f"::error::{exc}", file=sys.stderr)
        return 1

    release_tag = f"v{release_version}"
    head_sha = _git(repo, "rev-parse", "HEAD").lower()
    head_short = head_sha[:7]
    raw_commit_count = int(_git(repo, "rev-list", "--count", "HEAD"))
    commit_count = VERSION_CODE_OFFSET + raw_commit_count

    releases: list[dict[str, Any]] = []
    if args.releases_json and Path(args.releases_json).is_file():
        raw = Path(args.releases_json).read_text(encoding="utf-8").strip()
        if raw:
            parsed = json.loads(raw)
            if isinstance(parsed, list):
                releases = parsed

    existing_git_tags = {t.strip() for t in _git(repo, "tag", "--list", check=False).splitlines() if t.strip()}
    published_release_tags = {
        str(rel.get("tag_name") or "").strip()
        for rel in releases
        if isinstance(rel, dict) and not rel.get("draft", False) and str(rel.get("tag_name") or "").strip()
    }
    already_published = (release_tag in existing_git_tags) or (release_tag in published_release_tags)

    def resolve_tag(tag: str) -> str | None:
        out = _git(repo, "rev-list", "-n", "1", f"refs/tags/{tag}", check=False)
        return out if out and HEX_SHA_RE.match(out) else None

    last_tag, last_sha, last_is_pre = find_last_release_commit(releases, resolve_tag_sha=resolve_tag)
    head_release_tag = find_head_release_tag(repo)
    skip_for_release_tag = bool(head_release_tag) and (not args.force)

    base_ref = resolve_base_ref(repo, args.base_sha)
    version_changed, base_manifest_ver, base_interface_ver = detect_version_change(
        repo,
        release_version,
        base_ref,
    )

    # push 必须检测到版本号相对基线确实发生变更；workflow_dispatch 面向当前版本执行，仅受重复发布与 HEAD Tag 约束
    version_gate_ok = version_changed if event == "push" else True
    eligible_for_publish = (not skip_for_release_tag) and (not already_published) and version_gate_ok

    if args.dry_run:
        should_publish = False
        should_build = False
    elif args.no_publish:
        should_publish = False
        should_build = (event == "workflow_dispatch") or args.force
    else:
        should_publish = args.force or eligible_for_publish
        should_build = should_publish

    changelog_md, new_commit_count = build_changelog(repo, last_sha, head_sha)
    if args.changelog_out:
        Path(args.changelog_out).write_text(changelog_md + "\n", encoding="utf-8", newline="\n")

    release_kind = "预发布版 (Pre-release)" if is_prerelease else "正式版 (Release)"
    if args.dry_run:
        reason = (
            f"dry-run 模式（目标 {release_tag} / {release_kind}，version_changed={version_changed}，"
            f"already_published={already_published}，eligible={eligible_for_publish}）"
        )
    elif args.no_publish:
        if should_build:
            reason = f"手动仅构建校验模式（publish_release=false），使用版本号 {release_version} 构建但不发布 Release"
        else:
            reason = f"非发布模式（no-publish），已跳过构建与发布（目标 {release_tag}）"
    elif skip_for_release_tag:
        reason = f"HEAD ({head_short}) 已存在发布标签 {head_release_tag}，由 Tag Release 负责构建发布，跳过重复构建"
    elif already_published and not args.force:
        reason = (
            f"版本号 {release_version} 对应的 {release_tag} 已发布（已存在于 Git Tag 或 GitHub Releases），"
            "跳过重复构建与发布"
        )
    elif event == "push" and not version_changed and not args.force:
        reason = (
            f"本次推送未变更版本号（manifest/interface 均为 {release_version}，"
            f"基线为 {base_manifest_ver or '无'}/{base_interface_ver or '无'}），跳过构建与发布"
        )
    elif args.force and (already_published or skip_for_release_tag or not version_changed):
        reason = f"已指定 force=true，强制构建并覆盖发布 {release_tag}（{release_kind}）"
    elif event == "workflow_dispatch":
        reason = f"手动触发发版：检测到未发布的新版本号 {release_version}，将构建并发布 {release_tag}（{release_kind}）"
    else:
        prev_label = base_manifest_ver or "初始"
        reason = f"检测到版本号更新（{prev_label} -> {release_version}），将构建并发布 {release_tag}（{release_kind}）"

    outputs = {
        "should_build": "true" if should_build else "false",
        "should_publish": "true" if should_publish else "false",
        "release_version": release_version,
        "release_tag": release_tag,
        "is_prerelease": "true" if is_prerelease else "false",
        "manifest_version": release_version,
        "interface_version": interface_version,
        "version_changed": "true" if version_changed else "false",
        "already_published": "true" if already_published else "false",
        "skip_for_release_tag": "true" if skip_for_release_tag else "false",
        "head_release_tag": head_release_tag or "",
        "head_sha": head_sha,
        "head_short": head_short,
        "commit_count": str(commit_count),
        "last_tag": last_tag or "",
        "last_sha": last_sha or "",
        "last_is_prerelease": "true" if last_is_pre else "false",
        "new_commit_count": str(new_commit_count),
        "reason": reason,
    }

    if args.github_output:
        write_github_output(Path(args.github_output), outputs)

    for k, v in outputs.items():
        print(f"{k}={v}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
