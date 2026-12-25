#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""同步整合本仓与上游源版贡献者名单，生成 Android 内置快照、头像墙文档与双语 README 贡献者区块。

产物：
1. app/src/main/assets/contributors.json（APK 离线内置快照 + 客户端动态拉取唯一数据源）
2. CONTRIBUTORS.md（根目录圆形头像墙与分类贡献者表格）
3. README.md / README.en.md（标记区块内的双语圆形头像墙与分类贡献者名单）

幂等性约定：
- 比对既有 contributors.json 的 schema_version / repos / stats / contributors 数组；
- 若核心贡献数据完全一致，则复用原 generated_at，保证重复定时任务对全部 4 份产物产生 0 diff。
"""

from __future__ import annotations

import argparse
import datetime as dt
import html
import json
import os
import re
import sys
import urllib.error
import urllib.parse
import urllib.request
from collections.abc import Callable, Iterable, Mapping, Sequence
from dataclasses import dataclass
from pathlib import Path
from typing import Any, Literal

SCHEMA_VERSION = 1
PETITMEOW_REPO = "huanxin886/PetitMeow"
UPSTREAM_REPO = "architect9331/MaaPetit"
GITHUB_API_BASE = "https://api.github.com"
GITHUB_API_HOST = "api.github.com"

AVATAR_WALL_COLUMNS = 7
AVATAR_FETCH_SIZE = 128
AVATAR_WALL_IMG_PX = 64
AVATAR_TABLE_IMG_PX = 28

DEFAULT_JSON_REL_PATH = Path("app/src/main/assets/contributors.json")
DEFAULT_MD_REL_PATH = Path("CONTRIBUTORS.md")
DEFAULT_README_ZH_REL_PATH = Path("README.md")
DEFAULT_README_EN_REL_PATH = Path("README.en.md")

CONTRIBUTORS_START_MARKER = "<!-- CONTRIBUTORS:START -->"
CONTRIBUTORS_END_MARKER = "<!-- CONTRIBUTORS:END -->"

KNOWN_BOT_LOGINS = frozenset({
    "copilot",
    "copilot-swe-agent",
    "dependabot",
    "renovate",
})

NEXT_LINK_RE = re.compile(r'<([^>]+)>\s*;\s*rel="next"')


def utc_now_iso() -> str:
    """返回精确到秒的 UTC ISO-8601 时间戳。"""
    return dt.datetime.now(dt.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


def is_bot_account(item: Mapping[str, Any]) -> bool:
    """判定是否为 GitHub 机器人或自动化代理账号。"""
    login = str(item.get("login") or "").strip()
    if not login:
        return True
    account_type = str(item.get("type") or "").strip().lower()
    if account_type == "bot":
        return True
    lower = login.lower()
    if lower.endswith("[bot]"):
        return True
    return lower in KNOWN_BOT_LOGINS


def normalize_avatar_url(raw_url: str | None, login: str) -> str:
    """规范化 GitHub 头像基础 URL，去掉尺寸参数以便调用方按需附加 ?s=128。"""
    candidate = str(raw_url or "").strip()
    if not candidate:
        return f"https://avatars.githubusercontent.com/{urllib.parse.quote(login)}"

    parsed = urllib.parse.urlsplit(candidate)
    if not parsed.scheme or not parsed.netloc:
        return candidate

    filtered_query = [
        (k, v)
        for k, v in urllib.parse.parse_qsl(parsed.query, keep_blank_values=True)
        if k.lower() not in {"s", "size"}
    ]
    clean_query = urllib.parse.urlencode(filtered_query)
    return urllib.parse.urlunsplit((parsed.scheme, parsed.netloc, parsed.path, clean_query, ""))


def avatar_url_with_size(clean_url: str, size: int = AVATAR_FETCH_SIZE) -> str:
    """为规范化后的头像 URL 安全附加尺寸参数。"""
    parsed = urllib.parse.urlsplit(clean_url)
    query_pairs = [
        (k, v)
        for k, v in urllib.parse.parse_qsl(parsed.query, keep_blank_values=True)
        if k.lower() not in {"s", "size"}
    ]
    query_pairs.append(("s", str(size)))
    return urllib.parse.urlunsplit(
        (parsed.scheme, parsed.netloc, parsed.path, urllib.parse.urlencode(query_pairs), "")
    )


def _validate_github_api_url(url: str) -> str:
    """严格校验目标 URL 仅限 https://api.github.com/...，防 Link 或重定向透传 GITHUB_TOKEN。"""
    candidate = url.strip()
    if not candidate or any(ch in candidate for ch in ("\r", "\n", "\t", " ", "\\")):
        raise ValueError(f"Unsafe GitHub API URL rejected: {url!r}")
    parsed = urllib.parse.urlsplit(candidate)
    try:
        port = parsed.port
    except ValueError as exc:
        raise ValueError(f"Invalid port in GitHub API URL: {url!r}") from exc
    if (
        parsed.scheme.lower() != "https"
        or (parsed.hostname or "").lower() != GITHUB_API_HOST
        or parsed.username is not None
        or parsed.password is not None
        or port not in (None, 443)
        or not parsed.path.startswith("/")
    ):
        raise ValueError(
            f"Untrusted GitHub API URL rejected (only https://{GITHUB_API_HOST}/... is allowed): {url!r}"
        )
    return candidate


def _parse_next_link(link_header: str | None) -> str | None:
    if not link_header:
        return None
    for part in link_header.split(","):
        match = NEXT_LINK_RE.search(part)
        if match:
            return _validate_github_api_url(match.group(1))
    return None


class _SafeGitHubRedirectHandler(urllib.request.HTTPRedirectHandler):
    """仅允许同源 https://api.github.com/... 重定向，防止跨主机或降级重定向泄露 Authorization。"""

    def redirect_request(
        self,
        req: urllib.request.Request,
        fp: Any,
        code: int,
        msg: str,
        headers: Any,
        newurl: str,
    ) -> urllib.request.Request | None:
        resolved = urllib.parse.urljoin(req.full_url, newurl)
        _validate_github_api_url(resolved)
        return super().redirect_request(req, fp, code, msg, headers, resolved)


def _default_http_get(url: str, headers: dict[str, str], timeout: int) -> tuple[int, dict[str, str], bytes]:
    safe_url = _validate_github_api_url(url)
    req = urllib.request.Request(safe_url, headers=headers, method="GET")
    opener = urllib.request.build_opener(_SafeGitHubRedirectHandler())
    with opener.open(req, timeout=timeout) as resp:
        status = getattr(resp, "status", 200)
        resp_headers = {k.lower(): v for k, v in resp.headers.items()}
        body = resp.read()
        return status, resp_headers, body


def fetch_repo_contributors(
    repo: str,
    token: str | None = None,
    *,
    http_get: Callable[[str, dict[str, str], int], tuple[int, dict[str, str], bytes]] | None = None,
    timeout: int = 30,
) -> list[dict[str, Any]]:
    """分页拉取指定仓库的全部非匿名贡献者记录。"""
    getter = http_get or _default_http_get
    headers = {
        "Accept": "application/vnd.github+json",
        "X-GitHub-Api-Version": "2022-11-28",
        "User-Agent": "PetitMeow-Contributors-Sync",
    }
    if token:
        headers["Authorization"] = f"Bearer {token}"

    results: list[dict[str, Any]] = []
    next_url: str | None = _validate_github_api_url(
        f"{GITHUB_API_BASE}/repos/{repo}/contributors?per_page=100&anon=false"
    )
    page = 1

    while next_url:
        safe_next_url = _validate_github_api_url(next_url)
        try:
            status, resp_headers, raw_body = getter(safe_next_url, headers, timeout)
        except urllib.error.HTTPError as exc:
            detail = exc.read().decode("utf-8", errors="replace")[:300]
            raise RuntimeError(f"GitHub API error {exc.code} for {repo}: {detail}") from exc
        except urllib.error.URLError as exc:
            raise RuntimeError(f"Network error while fetching {repo}: {exc.reason}") from exc

        if status == 204 or not raw_body.strip():
            break
        if status < 200 or status >= 300:
            raise RuntimeError(f"Unexpected HTTP {status} for {repo}")

        page_items = json.loads(raw_body.decode("utf-8"))
        if not isinstance(page_items, list):
            raise RuntimeError(f"Unexpected payload type for {repo}: expected list")
        if not page_items:
            break

        results.extend(item for item in page_items if isinstance(item, dict))

        # 优先遵循响应头 Link rel="next"；无 Link 头时仅在满页才翻页兜底
        lower_headers = {k.lower(): v for k, v in resp_headers.items()}
        if "link" in lower_headers:
            next_url = _parse_next_link(lower_headers.get("link"))
        elif len(page_items) >= 100:
            page += 1
            next_url = f"{GITHUB_API_BASE}/repos/{repo}/contributors?per_page=100&anon=false&page={page}"
        else:
            next_url = None

    return results


def merge_contributors(
    petitmeow_items: Iterable[Mapping[str, Any]],
    upstream_items: Iterable[Mapping[str, Any]],
) -> list[dict[str, Any]]:
    """按 login 大小写不敏感合并两仓贡献者，过滤机器人并按既定规则排序。"""
    merged: dict[str, dict[str, Any]] = {}

    def ingest(items: Iterable[Mapping[str, Any]], source_key: str) -> None:
        for item in items:
            if is_bot_account(item):
                continue
            raw_login = str(item.get("login") or "").strip()
            key = raw_login.lower()
            commits = max(0, int(item.get("contributions") or 0))
            if commits <= 0:
                continue

            raw_avatar = item.get("avatar_url")
            avatar = normalize_avatar_url(str(raw_avatar) if raw_avatar else None, raw_login)
            html_url = str(item.get("html_url") or "").strip() or f"https://github.com/{raw_login}"

            entry = merged.get(key)
            if entry is None:
                entry = {
                    "login": raw_login,
                    "avatar_url": avatar,
                    "html_url": html_url,
                    "petitmeow_commits": 0,
                    "upstream_commits": 0,
                }
                merged[key] = entry
            elif source_key == "petitmeow":
                # 若同一用户同时出现在两仓，优先采用本仓记录中的展示大小写与链接
                entry["login"] = raw_login
                entry["avatar_url"] = avatar
                entry["html_url"] = html_url

            if source_key == "petitmeow":
                entry["petitmeow_commits"] += commits
            else:
                entry["upstream_commits"] += commits

    ingest(petitmeow_items, "petitmeow")
    ingest(upstream_items, "upstream")

    contributors: list[dict[str, Any]] = []
    for entry in merged.values():
        pm = entry["petitmeow_commits"]
        up = entry["upstream_commits"]
        sources: list[str] = []
        if pm > 0:
            sources.append("petitmeow")
        if up > 0:
            sources.append("upstream")
        contributors.append(
            {
                "login": entry["login"],
                "avatar_url": entry["avatar_url"],
                "html_url": entry["html_url"],
                "petitmeow_commits": pm,
                "upstream_commits": up,
                "total_commits": pm + up,
                "sources": sources,
            }
        )

    contributors.sort(
        key=lambda c: (
            0 if c["petitmeow_commits"] > 0 else 1,
            -c["petitmeow_commits"],
            -c["upstream_commits"],
            c["login"].lower(),
            c["login"],
        )
    )
    return contributors


def compute_stats(contributors: Iterable[Mapping[str, Any]]) -> dict[str, int]:
    """计算总人数、本仓、上游及双仓重合统计。"""
    items = list(contributors)
    petitmeow_count = sum(1 for c in items if int(c.get("petitmeow_commits") or 0) > 0)
    upstream_count = sum(1 for c in items if int(c.get("upstream_commits") or 0) > 0)
    both_count = sum(
        1
        for c in items
        if int(c.get("petitmeow_commits") or 0) > 0 and int(c.get("upstream_commits") or 0) > 0
    )
    return {
        "total": len(items),
        "petitmeow": petitmeow_count,
        "upstream": upstream_count,
        "both": both_count,
    }


def build_contributors_payload(
    contributors: list[dict[str, Any]],
    *,
    petitmeow_repo: str = PETITMEOW_REPO,
    upstream_repo: str = UPSTREAM_REPO,
    generated_at: str | None = None,
    existing_payload: Mapping[str, Any] | None = None,
) -> dict[str, Any]:
    """构建 contributors.json 载荷；核心数据未变时沿用既有 generated_at 实现 0 diff 幂等。"""
    repos_meta = {
        "petitmeow": petitmeow_repo,
        "upstream": upstream_repo,
    }
    stats = compute_stats(contributors)

    resolved_generated_at = generated_at
    if resolved_generated_at is None and isinstance(existing_payload, Mapping):
        prev_ts = existing_payload.get("generated_at")
        if (
            isinstance(prev_ts, str)
            and prev_ts.strip()
            and existing_payload.get("schema_version") == SCHEMA_VERSION
            and existing_payload.get("repos") == repos_meta
            and existing_payload.get("stats") == stats
            and existing_payload.get("contributors") == contributors
        ):
            resolved_generated_at = prev_ts

    if not resolved_generated_at:
        resolved_generated_at = utc_now_iso()

    return {
        "schema_version": SCHEMA_VERSION,
        "generated_at": resolved_generated_at,
        "repos": repos_meta,
        "stats": stats,
        "contributors": contributors,
    }


def _escape_md_cell(text: str) -> str:
    return text.replace("|", "\\|").replace("\n", " ").strip()


def _format_sources_badge(sources: Iterable[str]) -> str:
    labels = []
    for s in sources:
        if s == "petitmeow":
            labels.append("本项目")
        elif s == "upstream":
            labels.append("上游源版")
    return " + ".join(labels)


@dataclass(frozen=True)
class _ReadmeLangConfig:
    intro: str
    stats_fmt: str
    empty_wall: str
    petitmeow_label_fmt: str
    upstream_label_fmt: str
    empty_group: str


_README_LANG_CONFIGS: dict[Literal["zh", "en"], _ReadmeLangConfig] = {
    "zh": _ReadmeLangConfig(
        intro=(
            "> 以下名单由 [`scripts/sync_contributors.py`](scripts/sync_contributors.py) "
            "自动合并同步并排除机器人账号，完整双仓贡献表见 [CONTRIBUTORS.md](CONTRIBUTORS.md)。"
        ),
        stats_fmt=(
            "> 共 **{total}** 位贡献者（本项目 **{petitmeow}** 位 · 上游源版 **{upstream}** 位 · "
            "双仓重合 **{both}** 位） · 更新时间：`{generated_at}`"
        ),
        empty_wall="_暂无贡献者数据。_",
        petitmeow_label_fmt="- **本项目（[`{repo}`](https://github.com/{repo})）**：{items}",
        upstream_label_fmt="- **上游源版（[`{repo}`](https://github.com/{repo})）**：{items}",
        empty_group="_暂无记录_",
    ),
    "en": _ReadmeLangConfig(
        intro=(
            "> Auto-synced from both repositories by "
            "[`scripts/sync_contributors.py`](scripts/sync_contributors.py) (bots excluded). "
            "See [CONTRIBUTORS.md](CONTRIBUTORS.md) for the full breakdown tables."
        ),
        stats_fmt=(
            "> **{total}** contributors total (**{petitmeow}** PetitMeow · "
            "**{upstream}** Upstream · **{both}** Both) · Updated: `{generated_at}`"
        ),
        empty_wall="_No contributors yet._",
        petitmeow_label_fmt="- **PetitMeow ([`{repo}`](https://github.com/{repo}))**: {items}",
        upstream_label_fmt="- **Upstream ([`{repo}`](https://github.com/{repo}))**: {items}",
        empty_group="_None yet_",
    ),
}


def _render_avatar_wall_lines(
    contributors: Sequence[Mapping[str, Any]],
    *,
    empty_notice: str = "_暂无贡献者数据。_",
) -> list[str]:
    """渲染 7 列圆形头像墙 HTML，供 CONTRIBUTORS.md 与双语 README 复用。"""
    if not contributors:
        return [empty_notice]

    lines: list[str] = ["<table>"]
    for idx in range(0, len(contributors), AVATAR_WALL_COLUMNS):
        chunk = contributors[idx : idx + AVATAR_WALL_COLUMNS]
        lines.append("  <tr>")
        for c in chunk:
            login = str(c["login"])
            esc_login = html.escape(login)
            esc_url = html.escape(str(c["html_url"]), quote=True)
            sized_avatar = avatar_url_with_size(str(c["avatar_url"]), AVATAR_FETCH_SIZE)
            esc_avatar = html.escape(sized_avatar, quote=True)
            total_commits = int(c.get("total_commits") or 0)
            commit_word = "commit" if total_commits == 1 else "commits"
            lines.append(
                f'    <td align="center" valign="top" width="110">'
                f'<a href="{esc_url}" title="{esc_login} ({total_commits} {commit_word})">'
                f'<img src="{esc_avatar}" width="{AVATAR_WALL_IMG_PX}" height="{AVATAR_WALL_IMG_PX}" '
                f'alt="{esc_login}" style="border-radius: 50%;" />'
                f'<br /><sub><b>{esc_login}</b></sub></a></td>'
            )
        lines.append("  </tr>")
    lines.append("</table>")
    return lines


def _format_inline_contributor_list(
    contributors: Sequence[Mapping[str, Any]],
    *,
    show_both_breakdown: bool,
    empty_notice: str,
) -> str:
    """将分组贡献者渲染为单行可点击链接列表，确保 README 正文直接可见完整名单。"""
    if not contributors:
        return empty_notice
    items: list[str] = []
    for c in contributors:
        login = str(c["login"])
        pm = int(c.get("petitmeow_commits") or 0)
        up = int(c.get("upstream_commits") or 0)
        if show_both_breakdown and pm > 0 and up > 0:
            count_text = f"{pm}+{up}"
        elif pm > 0:
            count_text = str(pm)
        else:
            count_text = str(up)
        items.append(f"[{_escape_md_cell(login)}]({c['html_url']}) (`{count_text}`)")
    return " · ".join(items)


def render_readme_contributors_block(
    payload: Mapping[str, Any],
    *,
    lang: Literal["zh", "en"],
) -> str:
    """渲染带起止标记的双语 README 贡献者区块（头像墙 + 分类可见名单）。"""
    cfg = _README_LANG_CONFIGS.get(lang)
    if cfg is None:
        raise ValueError(f"Unsupported README language: {lang!r}")

    repos = payload.get("repos") or {}
    petitmeow_repo = str(repos.get("petitmeow") or PETITMEOW_REPO)
    upstream_repo = str(repos.get("upstream") or UPSTREAM_REPO)
    stats = payload.get("stats") or {}
    generated_at = str(payload.get("generated_at") or "")
    contributors: list[Mapping[str, Any]] = list(payload.get("contributors") or [])

    petitmeow_list = [c for c in contributors if int(c.get("petitmeow_commits") or 0) > 0]
    upstream_only_list = [c for c in contributors if int(c.get("petitmeow_commits") or 0) == 0]

    lines: list[str] = [
        CONTRIBUTORS_START_MARKER,
        cfg.intro,
        ">",
        cfg.stats_fmt.format(
            total=stats.get("total", len(contributors)),
            petitmeow=stats.get("petitmeow", len(petitmeow_list)),
            upstream=stats.get("upstream", 0),
            both=stats.get("both", 0),
            generated_at=generated_at,
        ),
        "",
    ]
    lines.extend(_render_avatar_wall_lines(contributors, empty_notice=cfg.empty_wall))
    lines.extend([
        "",
        cfg.petitmeow_label_fmt.format(
            repo=petitmeow_repo,
            items=_format_inline_contributor_list(
                petitmeow_list,
                show_both_breakdown=True,
                empty_notice=cfg.empty_group,
            ),
        ),
        cfg.upstream_label_fmt.format(
            repo=upstream_repo,
            items=_format_inline_contributor_list(
                upstream_only_list,
                show_both_breakdown=False,
                empty_notice=cfg.empty_group,
            ),
        ),
        CONTRIBUTORS_END_MARKER,
    ])
    return "\n".join(lines)


def replace_marked_block(
    doc_text: str,
    new_block: str,
    *,
    start_marker: str = CONTRIBUTORS_START_MARKER,
    end_marker: str = CONTRIBUTORS_END_MARKER,
    label: str = "",
) -> str:
    """精确替换文档内唯一一对起止标记及其中间内容，缺失、重复或倒序时显式报错。"""
    prefix = f"{label}: " if label else ""
    start_count = doc_text.count(start_marker)
    end_count = doc_text.count(end_marker)
    if start_count != 1 or end_count != 1:
        raise ValueError(
            f"{prefix}expected exactly 1 {start_marker!r} and 1 {end_marker!r}, "
            f"found start={start_count}, end={end_count}"
        )
    start_idx = doc_text.index(start_marker)
    end_idx = doc_text.index(end_marker)
    if start_idx >= end_idx:
        raise ValueError(f"{prefix}{start_marker!r} appears after {end_marker!r}")

    normalized_block = new_block.strip("\n")
    return doc_text[:start_idx] + normalized_block + doc_text[end_idx + len(end_marker) :]


def render_contributors_markdown(payload: Mapping[str, Any]) -> str:
    """渲染包含圆形头像墙与分类表格的 CONTRIBUTORS.md 文档。"""
    repos = payload.get("repos") or {}
    petitmeow_repo = str(repos.get("petitmeow") or PETITMEOW_REPO)
    upstream_repo = str(repos.get("upstream") or UPSTREAM_REPO)
    stats = payload.get("stats") or {}
    generated_at = str(payload.get("generated_at") or "")
    contributors: list[Mapping[str, Any]] = list(payload.get("contributors") or [])

    petitmeow_list = [c for c in contributors if int(c.get("petitmeow_commits") or 0) > 0]
    upstream_only_list = [c for c in contributors if int(c.get("petitmeow_commits") or 0) == 0]

    lines: list[str] = [
        "# 开发者与贡献者名单 / Contributors",
        "",
        "感谢每一位为 **PetitMeow（星布喵）** 及其上游源版贡献代码、视觉算法与反馈的开发者！",
        "",
        "> 本文件由 [`scripts/sync_contributors.py`](scripts/sync_contributors.py) 自动生成与定期同步，已自动排除机器人账号，请勿手动编辑。",
        "",
        f"- **统计总览**：共 **{stats.get('total', len(contributors))}** 位贡献者（本项目 **{stats.get('petitmeow', len(petitmeow_list))}** 位 · 上游源版 **{stats.get('upstream', 0)}** 位 · 双仓重合 **{stats.get('both', 0)}** 位）",
        f"- **数据来源**：本项目 [`{petitmeow_repo}`](https://github.com/{petitmeow_repo}) · 上游源版 [`{upstream_repo}`](https://github.com/{upstream_repo})",
        f"- **数据更新时间**：`{generated_at}`",
        "",
        "## 贡献者头像墙",
        "",
    ]

    lines.extend(_render_avatar_wall_lines(contributors, empty_notice="_暂无贡献者数据。_"))

    lines.extend([
        "",
        "## 本项目核心与贡献者",
        "",
        f"统计范围：[`{petitmeow_repo}`](https://github.com/{petitmeow_repo}) 提交者（含同时参与上游源版的开发者）。",
        "",
    ])

    if petitmeow_list:
        lines.extend([
            "| 头像 | 开发者 | 本项目提交 | 上游源版提交 | 合计 | 参与来源 |",
            "| :---: | :--- | :---: | :---: | :---: | :--- |",
        ])
        for c in petitmeow_list:
            login = str(c["login"])
            esc_login = html.escape(login)
            esc_url = html.escape(str(c["html_url"]), quote=True)
            sized_avatar = avatar_url_with_size(str(c["avatar_url"]), AVATAR_FETCH_SIZE)
            esc_avatar = html.escape(sized_avatar, quote=True)
            img_tag = (
                f'<img src="{esc_avatar}" width="{AVATAR_TABLE_IMG_PX}" height="{AVATAR_TABLE_IMG_PX}" '
                f'alt="{esc_login}" style="border-radius: 50%;" />'
            )
            profile_link = f"[{_escape_md_cell(login)}]({c['html_url']})"
            sources_text = _format_sources_badge(c.get("sources") or [])
            lines.append(
                f"| {img_tag} | {profile_link} | {c['petitmeow_commits']} | "
                f"{c['upstream_commits']} | {c['total_commits']} | {sources_text} |"
            )
    else:
        lines.append("_暂无本项目提交记录。_")

    lines.extend([
        "",
        "## 上游源版贡献者",
        "",
        f"统计范围：[`{upstream_repo}`](https://github.com/{upstream_repo}) 提交者（已在上方「本项目核心与贡献者」列出的双仓贡献者不再重复计行）。",
        "",
    ])

    if upstream_only_list:
        lines.extend([
            "| 头像 | 开发者 | 上游源版提交 | 合计 |",
            "| :---: | :--- | :---: | :---: |",
        ])
        for c in upstream_only_list:
            login = str(c["login"])
            esc_login = html.escape(login)
            sized_avatar = avatar_url_with_size(str(c["avatar_url"]), AVATAR_FETCH_SIZE)
            esc_avatar = html.escape(sized_avatar, quote=True)
            img_tag = (
                f'<img src="{esc_avatar}" width="{AVATAR_TABLE_IMG_PX}" height="{AVATAR_TABLE_IMG_PX}" '
                f'alt="{esc_login}" style="border-radius: 50%;" />'
            )
            profile_link = f"[{_escape_md_cell(login)}]({c['html_url']})"
            lines.append(
                f"| {img_tag} | {profile_link} | {c['upstream_commits']} | {c['total_commits']} |"
            )
    else:
        lines.append("_暂无其他上游源版贡献者记录。_")

    lines.append("")
    return "\n".join(lines)


def read_existing_json(path: Path) -> dict[str, Any] | None:
    """读取既有 contributors.json；文件不存在或解析失败时返回 None。"""
    if not path.is_file():
        return None
    try:
        loaded = json.loads(path.read_text(encoding="utf-8"))
        return loaded if isinstance(loaded, dict) else None
    except (OSError, ValueError):
        return None


def sync_contributors(
    repo_root: Path,
    *,
    token: str | None = None,
    petitmeow_repo: str = PETITMEOW_REPO,
    upstream_repo: str = UPSTREAM_REPO,
    json_path: Path | None = None,
    md_path: Path | None = None,
    readme_zh_path: Path | None = None,
    readme_en_path: Path | None = None,
    require_readmes: bool = False,
    http_get: Callable[[str, dict[str, str], int], tuple[int, dict[str, str], bytes]] | None = None,
    generated_at: str | None = None,
    dry_run: bool = False,
) -> dict[str, Any]:
    """拉取双仓贡献者、合并去重并写出 UTF-8 无 BOM 产物（含双语 README 标记区块）。"""
    resolved_json_path = json_path or (repo_root / DEFAULT_JSON_REL_PATH)
    resolved_md_path = md_path or (repo_root / DEFAULT_MD_REL_PATH)
    resolved_readme_zh = readme_zh_path or (repo_root / DEFAULT_README_ZH_REL_PATH)
    resolved_readme_en = readme_en_path or (repo_root / DEFAULT_README_EN_REL_PATH)

    petitmeow_raw = fetch_repo_contributors(petitmeow_repo, token=token, http_get=http_get)
    upstream_raw = fetch_repo_contributors(upstream_repo, token=token, http_get=http_get)

    contributors = merge_contributors(petitmeow_raw, upstream_raw)
    existing_payload = read_existing_json(resolved_json_path)
    payload = build_contributors_payload(
        contributors,
        petitmeow_repo=petitmeow_repo,
        upstream_repo=upstream_repo,
        generated_at=generated_at,
        existing_payload=existing_payload,
    )
    markdown_text = render_contributors_markdown(payload)

    # 先校验并渲染两个 README，确保标记缺失或损坏时在任何写入之前失败
    readme_updates: list[tuple[Path, str]] = []
    readme_targets: tuple[tuple[Path, Literal["zh", "en"]], ...] = (
        (resolved_readme_zh, "zh"),
        (resolved_readme_en, "en"),
    )
    for target_path, lang in readme_targets:
        if target_path.is_file():
            doc_text = target_path.read_text(encoding="utf-8")
            block = render_readme_contributors_block(payload, lang=lang)
            updated_text = replace_marked_block(doc_text, block, label=str(target_path))
            readme_updates.append((target_path, updated_text))
        elif require_readmes:
            raise FileNotFoundError(f"Required README not found: {target_path}")

    if not dry_run:
        resolved_json_path.parent.mkdir(parents=True, exist_ok=True)
        resolved_md_path.parent.mkdir(parents=True, exist_ok=True)
        json_text = json.dumps(payload, ensure_ascii=False, indent=2) + "\n"
        resolved_json_path.write_text(json_text, encoding="utf-8", newline="\n")
        resolved_md_path.write_text(markdown_text, encoding="utf-8", newline="\n")
        for target_path, updated_text in readme_updates:
            target_path.write_text(updated_text, encoding="utf-8", newline="\n")

    return payload


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="同步本仓与上游源版贡献者名单")
    parser.add_argument(
        "--repo-root",
        type=Path,
        default=Path(__file__).resolve().parent.parent,
        help="仓库根目录（默认为脚本上层目录）",
    )
    parser.add_argument(
        "--dry-run",
        action="store_true",
        help="仅拉取、校验 README 标记并打印统计摘要，不写出文件",
    )
    args = parser.parse_args(argv)

    token = os.environ.get("GITHUB_TOKEN") or os.environ.get("GH_TOKEN") or None
    if token is not None:
        token = token.strip() or None

    payload = sync_contributors(
        args.repo_root.resolve(),
        token=token,
        require_readmes=True,
        dry_run=args.dry_run,
    )
    stats = payload["stats"]
    print(
        f"[OK] 贡献者同步完成: total={stats['total']}, "
        f"petitmeow={stats['petitmeow']}, upstream={stats['upstream']}, both={stats['both']}"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
