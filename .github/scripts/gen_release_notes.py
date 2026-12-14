#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""仅基于 Git 提交标题自动生成分类 Release 更新说明（零第三方依赖）。

核心约定：
- 只读取 `git log <base>..<head> --no-merges --pretty=format:%s`，不读取业务源码。
- 自动计算前序对比基线 tag：
  - 正式版（vX.Y.Z）：对比上一个可达的正式版 tag，避免被中间 beta/preview 截断；
  - Beta/RC 预发布版（vX.Y.Z-beta.N 等）：忽略每日 preview 快照，对比上一个可达的非 preview tag；
  - 每日预览版（*-preview.* / *.preview.*）：支持 --base 显式传入或对比最近可达 SemVer tag；
  - 首个 tag 或无可达前序 tag 时安全降级为最近若干条非合并提交。
- 按 Conventional Commits 前缀 + 中文关键词兜底分为四类（新功能 / Bug 修复 / 优化调整 / 移除与变更），
  自动折叠开发者杂项提交（chore/ci/build/docs/test/release/wip/版本号 bump/Merge 等）并统计数量。
"""
from __future__ import annotations

import argparse
import dataclasses
import json
import os
import re
import subprocess
import sys
from pathlib import Path
from typing import Iterable

SEMVER_TAG_RE = re.compile(r"^v?(\d+)\.(\d+)\.(\d+)(?:-([0-9A-Za-z.]+))?$")
PREVIEW_TAG_RE = re.compile(
    r"^v?\d+\.\d+\.\d+(?:-[0-9A-Za-z.]+)?\.preview\.\d+|^v?\d+\.\d+\.\d+-preview\.\d+",
    re.IGNORECASE,
)
CC_RE = re.compile(r"^([A-Za-z][A-Za-z0-9_-]*)(?:\(([^)]+)\))?(!)?\s*[:：]\s*(.+)$")
REVERT_RE = re.compile(r'^revert\s+"(.+)"\s*$', re.IGNORECASE)
REVERT_PLAIN_RE = re.compile(r"^revert\s*[:：]?\s*(.+)$", re.IGNORECASE)
LEADING_BRACKET_RE = re.compile(r"^\[([^\]]+)\]\s*(.*)$")
BREAKING_PREFIX_RE = re.compile(r"^breaking(?:\s+change)?\s*[:：]\s*(.+)$", re.IGNORECASE)
MERGE_RE = re.compile(r"^merge\b", re.IGNORECASE)
VERSION_BUMP_RE = re.compile(
    r"^(?:v?\d+\.\d+\.\d+(?:-[0-9A-Za-z.]+)?(?:\s|$)|bump(?:\s+version|\s+metadata)?\b|release\s+v?\d+\.\d+)",
    re.IGNORECASE,
)

# 面向开发者的纯维护前缀（全部折叠，不作为用户更新条目展示）
DEV_TYPES = frozenset(
    {
        "chore",
        "ci",
        "build",
        "docs",
        "doc",
        "test",
        "tests",
        "release",
        "wip",
        "merge",
        "deps",
    }
)

# 仅面向开发/CI 流程的作用域：即使用 feat/fix 前缀也折叠为杂项
DEV_ONLY_SCOPES = frozenset(
    {
        "ci",
        "workflow",
        "workflows",
        "github",
        "release",
        "deps",
        "dependabot",
    }
)

FEAT_TYPES = frozenset({"feat", "feature", "add"})
FIX_TYPES = frozenset({"fix", "bugfix", "hotfix"})
OPT_TYPES = frozenset({"perf", "refactor", "style", "tune", "improve", "opt", "optimize"})
BREAKING_TYPES = frozenset({"remove", "revert", "deprecate", "delete", "drop"})

# 中文关键词兜底（无 Conventional Commit 前缀时按优先级匹配）
CN_BREAKING_KEYWORDS = ("移除", "删除", "下线", "禁用", "废弃", "回滚")
CN_FEAT_KEYWORDS = ("新增", "支持", "添加")
CN_FIX_KEYWORDS = ("修复", "解决", "修正")
CN_OPT_KEYWORDS = ("优化", "改进", "调整", "调优", "重构")

# 仅在以“关键词 + 冒号”形式出现时剥离冗余引导词，保留正常动宾语序
CN_STRIP_COLON_RE = re.compile(
    r"^(?:新增|支持|添加|修复|解决|修正|优化|改进|调整|调优|重构|移除|删除|下线|禁用|废弃|回滚)\s*[:：]\s*(.+)$"
)

CATEGORY_ORDER = (
    ("feat", "### ✨ 新功能"),
    ("fix", "### 🐛 Bug 修复"),
    ("opt", "### ⚡ 优化调整"),
    ("breaking", "### ⚠️ 移除与变更"),
)

DEFAULT_FALLBACK_COMMIT_LIMIT = 80


@dataclasses.dataclass
class ReleaseNotesResult:
    base_ref: str | None
    head_ref: str
    total_commits: int
    folded_count: int
    categories: dict[str, list[str]]

    def to_dict(self) -> dict[str, object]:
        return {
            "base_ref": self.base_ref,
            "head_ref": self.head_ref,
            "total_commits": self.total_commits,
            "folded_count": self.folded_count,
            "categories": self.categories,
        }


def parse_semver(tag: str) -> tuple[int, int, int, str] | None:
    m = SEMVER_TAG_RE.match(tag.strip())
    if not m:
        return None
    return int(m.group(1)), int(m.group(2)), int(m.group(3)), m.group(4) or ""


def is_preview_tag(tag: str) -> bool:
    return bool(PREVIEW_TAG_RE.match(tag.strip()))


def is_prerelease_tag(tag: str) -> bool:
    parsed = parse_semver(tag)
    return parsed is not None and bool(parsed[3])


def _pre_sort_key(pre: str) -> tuple[tuple[int, int | str], ...]:
    if not pre:
        return ()
    parts: list[tuple[int, int | str]] = []
    for ident in pre.split("."):
        if ident.isdigit():
            parts.append((0, int(ident)))
        else:
            parts.append((1, ident.lower()))
    return tuple(parts)


def semver_sort_key(tag: str) -> tuple[int, int, int, int, tuple[tuple[int, int | str], ...], str]:
    parsed = parse_semver(tag)
    if parsed is None:
        return (-1, -1, -1, -1, (), tag)
    major, minor, patch, pre = parsed
    # SemVer 2.0.0：同核心版本下，正式版（1）大于预发布版（0）
    return (major, minor, patch, 0 if pre else 1, _pre_sort_key(pre), tag)


def select_previous_tag(
    current_tag: str | None,
    candidates: Iterable[tuple[str, int]],
) -> str | None:
    """从可达候选 tag 列表 `(tag_name, commits_to_head)` 中选择最合适的对比基线。

    - 当前为正式版（无预发布后缀）：仅在可达的正式版 tag 中选最近基线，避免被中间 beta/preview 截断；
    - 当前为非 preview 预发布版（beta/rc/alpha）：过滤掉 preview 快照，在正式版与 beta/rc 中选最近基线；
    - 当前为 preview 或非 SemVer / 省略：在所有 SemVer tag 中选最近基线；
    - 距离相同（同提交多 tag）时优先选语义版本号更高者。
    """
    cur = (current_tag or "").strip()
    cur_semver = parse_semver(cur) if cur else None
    cur_is_preview = bool(cur) and is_preview_tag(cur)
    cur_is_stable = cur_semver is not None and not cur_semver[3]

    eligible: list[tuple[str, int]] = []
    for tag, dist in candidates:
        t = tag.strip()
        if not t or t == cur or dist <= 0:
            continue
        parsed = parse_semver(t)
        if parsed is None:
            continue
        if cur_is_stable:
            if parsed[3]:
                continue
        elif cur_semver is not None and not cur_is_preview:
            if is_preview_tag(t):
                continue
        eligible.append((t, dist))

    if not eligible:
        return None

    # 优先选距当前 HEAD 提交步数最近的祖先 tag；同距离按 SemVer 降序选最新版本
    min_dist = min(dist for _, dist in eligible)
    nearest = [tag for tag, dist in eligible if dist == min_dist]
    nearest.sort(key=semver_sort_key, reverse=True)
    return nearest[0]


def _is_dev_only_scope(scope: str) -> bool:
    if not scope:
        return False
    parts = [p.strip().lower() for p in re.split(r"[,/+\s]+", scope) if p.strip()]
    return bool(parts) and all(p in DEV_ONLY_SCOPES for p in parts)


def _format_with_scope(scope: str, body: str) -> str:
    text = body.strip()
    # 剥离可能重复套娃的前缀（例如 `feat(x): feat: xxx`）
    while True:
        nested = CC_RE.match(text)
        if not nested:
            break
        nested_type = nested.group(1).lower()
        if nested_type not in (FEAT_TYPES | FIX_TYPES | OPT_TYPES | BREAKING_TYPES | DEV_TYPES):
            break
        if not scope and nested.group(2):
            scope = nested.group(2).strip()
        text = nested.group(4).strip()

    # 若正文自带 `[模块]` 标签则保留，不再重复叠加 `(scope)`
    if LEADING_BRACKET_RE.match(text):
        return text
    if scope:
        return f"[{scope}] {text}"
    return text


def _classify_by_keywords(text: str) -> str | None:
    if "breaking change" in text.lower():
        return "breaking"
    if any(kw in text for kw in CN_BREAKING_KEYWORDS):
        return "breaking"
    if any(kw in text for kw in CN_FEAT_KEYWORDS):
        return "feat"
    if any(kw in text for kw in CN_FIX_KEYWORDS) or re.match(r"^(?:\[[^\]]+\]\s*)?修[^\s]", text):
        return "fix"
    if any(kw in text for kw in CN_OPT_KEYWORDS):
        return "opt"
    return None


def classify_commit(subject: str) -> tuple[str | None, str]:
    """将单条提交标题分类并清洗，返回 `(category_key | None, cleaned_text)`。

    返回 `None` 表示属于开发者杂项/合并/版本号 bump 或无法归类的细节提交，计入折叠统计。
    """
    raw = " ".join(subject.strip().split())
    if not raw:
        return None, ""
    if MERGE_RE.match(raw) or VERSION_BUMP_RE.match(raw):
        return None, ""

    # 1. `Revert "..."` / `Revert: ...`
    rev_q = REVERT_RE.match(raw)
    if rev_q:
        inner = rev_q.group(1).strip()
        inner_cc = CC_RE.match(inner)
        if inner_cc:
            cleaned_inner = _format_with_scope((inner_cc.group(2) or "").strip(), inner_cc.group(4))
        else:
            cleaned_inner = inner
        return "breaking", f"回滚：{cleaned_inner}"

    rev_p = REVERT_PLAIN_RE.match(raw)
    if rev_p and not CC_RE.match(raw):
        inner = rev_p.group(1).strip().strip('"')
        if inner:
            return "breaking", f"回滚：{inner}"

    # 2. `BREAKING CHANGE: ...`
    brk = BREAKING_PREFIX_RE.match(raw)
    if brk:
        return "breaking", brk.group(1).strip()

    # 3. Conventional Commits：`type(scope)!: description`
    cc = CC_RE.match(raw)
    if cc:
        cc_type = cc.group(1).lower()
        scope = (cc.group(2) or "").strip()
        is_bang = bool(cc.group(3))
        rest = cc.group(4).strip()
        if not rest:
            return None, ""

        has_breaking = is_bang or ("breaking change" in rest.lower())
        if not has_breaking:
            if cc_type in DEV_TYPES or _is_dev_only_scope(scope):
                return None, ""

        if has_breaking or cc_type in BREAKING_TYPES:
            rest = BREAKING_PREFIX_RE.sub(r"\1", rest).strip()
            if cc_type == "revert" and not rest.startswith("回滚"):
                cleaned = _format_with_scope(scope, rest)
                return "breaking", f"回滚：{cleaned}"
            return "breaking", _format_with_scope(scope, rest)
        if cc_type in FEAT_TYPES:
            return "feat", _format_with_scope(scope, rest)
        if cc_type in FIX_TYPES:
            return "fix", _format_with_scope(scope, rest)
        if cc_type in OPT_TYPES:
            return "opt", _format_with_scope(scope, rest)

        # 未识别的自定义前缀：尝试按正文关键词归类，否则作为杂项折叠
        kw_cat = _classify_by_keywords(rest)
        if kw_cat:
            return kw_cat, _format_with_scope(scope, rest)
        return None, ""

    # 4. 无 Conventional Commit 前缀：按中文关键词兜底
    kw_cat = _classify_by_keywords(raw)
    if kw_cat:
        # 仅剥离“新增：xxx / 修复：xxx”这类带冒号的重复引导词
        colon_m = CN_STRIP_COLON_RE.match(raw)
        cleaned = colon_m.group(1).strip() if colon_m else raw
        return kw_cat, cleaned

    return None, ""


def build_release_notes_from_subjects(
    subjects: Iterable[str],
    *,
    base_ref: str | None,
    head_ref: str,
) -> ReleaseNotesResult:
    categories: dict[str, list[str]] = {key: [] for key, _ in CATEGORY_ORDER}
    seen: dict[str, set[str]] = {key: set() for key, _ in CATEGORY_ORDER}
    total = 0
    folded = 0

    for subj in subjects:
        s = subj.strip()
        if not s:
            continue
        total += 1
        cat, text = classify_commit(s)
        if cat is None or not text:
            folded += 1
            continue
        norm_key = text.casefold()
        if norm_key in seen[cat]:
            continue
        seen[cat].add(norm_key)
        categories[cat].append(text)

    return ReleaseNotesResult(
        base_ref=base_ref,
        head_ref=head_ref,
        total_commits=total,
        folded_count=folded,
        categories=categories,
    )


def render_markdown(
    result: ReleaseNotesResult,
    *,
    compare_url: str | None = None,
) -> str:
    sections: list[str] = []
    has_items = False
    for key, heading in CATEGORY_ORDER:
        items = result.categories.get(key) or []
        if not items:
            continue
        has_items = True
        lines = [heading, ""]
        lines.extend(f"- {item}" for item in items)
        sections.append("\n".join(lines))

    if not has_items:
        if result.total_commits == 0:
            sections.append("> 本版本距上次发布无新增提交（强制触发重建）。")
        else:
            sections.append(f"> 本版本主要为构建、测试与细节维护（共 {result.folded_count} 项杂项改动）。")
    elif result.folded_count > 0:
        sections.append(f"> 另有 {result.folded_count} 项杂项/细节改动")

    if compare_url:
        sections.append(f"**完整提交对比**：{compare_url}")

    return "\n\n".join(sections)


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


def _ref_exists(repo: Path, ref: str) -> bool:
    res = subprocess.run(
        ["git", "rev-parse", "--verify", "--quiet", f"{ref}^{{commit}}"],
        cwd=str(repo),
        capture_output=True,
        text=True,
    )
    return res.returncode == 0


def _is_ancestor(repo: Path, ancestor: str, descendant: str) -> bool:
    res = subprocess.run(
        ["git", "merge-base", "--is-ancestor", ancestor, descendant],
        cwd=str(repo),
        capture_output=True,
    )
    return res.returncode == 0


def resolve_previous_tag(repo: Path, head_ref: str, current_tag: str | None) -> str | None:
    raw = _git(repo, "tag", "--merged", head_ref, check=False)
    if not raw:
        return None
    head_sha = _git(repo, "rev-parse", f"{head_ref}^{{commit}}", check=False)
    candidates: list[tuple[str, int]] = []
    for line in raw.splitlines():
        tag = line.strip()
        if not tag or tag == current_tag:
            continue
        if parse_semver(tag) is None:
            continue
        tag_sha = _git(repo, "rev-list", "-n", "1", f"refs/tags/{tag}", check=False)
        if not tag_sha or tag_sha == head_sha:
            continue
        dist_str = _git(repo, "rev-list", "--count", f"{tag_sha}..{head_sha}", check=False)
        try:
            dist = int(dist_str)
        except ValueError:
            continue
        if dist > 0:
            candidates.append((tag, dist))
    return select_previous_tag(current_tag, candidates)


def collect_commit_subjects(
    repo: Path,
    head_ref: str,
    base_ref: str | None,
    *,
    fallback_limit: int = DEFAULT_FALLBACK_COMMIT_LIMIT,
) -> tuple[list[str], str | None]:
    """只调用 `git log --no-merges --pretty=format:%s` 收集提交标题，严禁读取代码。"""
    if base_ref and _ref_exists(repo, base_ref):
        head_sha = _git(repo, "rev-parse", f"{head_ref}^{{commit}}")
        base_sha = _git(repo, "rev-parse", f"{base_ref}^{{commit}}")
        if base_sha == head_sha:
            return [], base_ref
        if _is_ancestor(repo, base_sha, head_sha):
            out = _git(
                repo,
                "log",
                f"{base_ref}..{head_ref}",
                "--no-merges",
                "--pretty=format:%s",
            )
            return [line for line in out.splitlines() if line.strip()], base_ref

    # 首个 tag、无前序 tag 或基线与 HEAD 分叉时安全降级
    out = _git(
        repo,
        "log",
        head_ref,
        "--no-merges",
        f"-n{fallback_limit}",
        "--pretty=format:%s",
    )
    return [line for line in out.splitlines() if line.strip()], None


def generate_release_notes(
    repo: Path,
    *,
    tag: str | None = None,
    head: str | None = None,
    base: str | None = None,
    fallback_limit: int = DEFAULT_FALLBACK_COMMIT_LIMIT,
) -> ReleaseNotesResult:
    resolved_head = (head or "").strip()
    if not resolved_head:
        if tag and _ref_exists(repo, f"refs/tags/{tag}"):
            resolved_head = tag
        else:
            resolved_head = "HEAD"

    resolved_base = (base or "").strip() or None
    if resolved_base is None:
        resolved_base = resolve_previous_tag(repo, resolved_head, tag)

    subjects, effective_base = collect_commit_subjects(
        repo,
        resolved_head,
        resolved_base,
        fallback_limit=fallback_limit,
    )
    return build_release_notes_from_subjects(
        subjects,
        base_ref=effective_base,
        head_ref=resolved_head,
    )


def _write_github_output(path: Path, values: dict[str, str]) -> None:
    with path.open("a", encoding="utf-8", newline="\n") as fh:
        for key, value in values.items():
            fh.write(f"{key}={value}\n")


def main(argv: list[str] | None = None) -> int:
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    parser = argparse.ArgumentParser(description="仅从 Git 提交标题自动生成分类 Release 更新说明")
    parser.add_argument("--repo", default=".", help="Git 仓库根目录")
    parser.add_argument("--tag", default="", help="当前发布 Tag（如 v0.3.5 或 v0.3.5-beta.2）")
    parser.add_argument("--head", default="", help="目标提交/引用（默认优先用 --tag，否则 HEAD）")
    parser.add_argument("--base", default="", help="显式指定对比基线 tag/commit（留空则自动计算）")
    parser.add_argument("--repo-slug", default="", help="仓库 owner/name，提供时附加完整提交对比链接")
    parser.add_argument("--fallback-limit", type=int, default=DEFAULT_FALLBACK_COMMIT_LIMIT)
    parser.add_argument("--out", default="", help="将生成的 Markdown 写入文件（留空则打印到 stdout）")
    parser.add_argument("--github-output", default="", help="向 GITHUB_OUTPUT 写入 base_tag/total_commits/folded_count")
    parser.add_argument("--json", action="store_true", help="输出 JSON 诊断结果到 stdout")
    args = parser.parse_args(argv)

    repo = Path(args.repo).resolve()
    tag = args.tag.strip() or None
    result = generate_release_notes(
        repo,
        tag=tag,
        head=args.head.strip() or None,
        base=args.base.strip() or None,
        fallback_limit=max(1, args.fallback_limit),
    )

    compare_url = None
    repo_slug = args.repo_slug.strip()
    compare_head = tag or result.head_ref
    if repo_slug and result.base_ref and compare_head:
        compare_url = f"https://github.com/{repo_slug}/compare/{result.base_ref}...{compare_head}"

    md = render_markdown(result, compare_url=compare_url)

    if args.out:
        out_path = Path(args.out)
        out_path.parent.mkdir(parents=True, exist_ok=True)
        out_path.write_text(md + "\n", encoding="utf-8", newline="\n")

    if args.github_output:
        _write_github_output(
            Path(args.github_output),
            {
                "base_tag": result.base_ref or "",
                "total_commits": str(result.total_commits),
                "folded_count": str(result.folded_count),
            },
        )

    if args.json:
        payload = result.to_dict()
        payload["markdown"] = md
        payload["compare_url"] = compare_url
        print(json.dumps(payload, ensure_ascii=False, indent=2))
    elif not args.out:
        print(md)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
