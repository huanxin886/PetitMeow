#!/usr/bin/env python3
"""PetitMeow 文档与 App 诊断 SSOT 确定性编译器。

读取仓库内单一事实源：
  - `config/docs_src/errors/*.json`（87 条 ObservabilityErrorCode + UNKNOWN + 37 条预检/拜访码）
  - `resource/interface.json`、`config/interface_src/meta.json`、`config/interface_src/options/`
  - `resource/manifest.json`
  - Kotlin 源码 `ObservabilitySchema.kt` / `CrossEndErrorCodes.kt` / `StorageErrorCode.kt` / `PiPipelineDeepMerger.kt`

确定性产出（UTF-8 无 BOM、纯 LF、键顺序稳定，兼容 `PiAssetsConventionPlugin` `DETERMINISTIC_ZIP_TIME`）：
  1. `app/src/main/res/values/strings_obs_generated.xml`
  2. `app/src/main/res/values-en/strings_obs_generated.xml`
  3. `app/src/main/java/com/aliothmoon/maafw/diagnostics/ObsErrorStrings.kt`
  4. `resource/resource/data/help_index.json`（零 `http(s)://`，gzip <= 30 KiB）
  5. `docs/zh/reference/error-codes.md` & `docs/en/reference/error-codes.md`
  6. `docs/zh/reference/tasks.md` & `docs/en/reference/tasks.md`

用法：
  python scripts/build_docs_ssot.py          # 生成并写盘全部产物
  python scripts/build_docs_ssot.py --check  # 校验磁盘产物与编译结果零漂移，有差异或违规返回非 0
"""

from __future__ import annotations

import argparse
import gzip
import json
import re
import sys
from collections import Counter
from dataclasses import dataclass
from pathlib import Path
from typing import Any

SCHEMA_VERSION = 1
MAX_HELP_INDEX_GZIP_BYTES = 48 * 1024
CJK_PATTERN = re.compile(r"[\u3400-\u4dbf\u4e00-\u9fff\uf900-\ufaff]")
ID_PATTERN = re.compile(r"^[a-z0-9][a-z0-9_-]*$")
ANCHOR_PATTERN = re.compile(r"^[A-Za-z0-9_.-]+$")

DOMAIN_ORDER: tuple[str, ...] = (
    "runtime",
    "cross_end",
    "storage_and_config",
    "precheck_and_visit",
)

DOMAIN_TITLES: dict[str, tuple[str, str]] = {
    "runtime": ("运行时与授权/显示/调度（Runtime）", "Runtime, Auth, Display & Dispatch"),
    "cross_end": ("跨端同源错误码（Cross-End / C++ Agent）", "Cross-End Error Codes (Kotlin + C++ Agent)"),
    "storage_and_config": ("持久化存储与配置预检（Storage & Config）", "Storage, Migration & Config Validation"),
    "precheck_and_visit": ("运行前环境预检与拜访状态（Precheck & Visit）", "Precheck, Prepare & Visit Failure Codes"),
}

VALID_ACTION_TYPES: tuple[str, ...] = (
    "OPEN_SHIZUKU_AUTH",
    "SWITCH_BACKEND",
    "OPEN_DEVELOPER_SETTINGS",
    "OPEN_BATTERY_OPTIMIZATION",
    "OPEN_CALIBRATION",
    "JUMP_SETTING_INFERENCE",
    "JUMP_SETTING_DISPLAY",
    "JUMP_TASK_OPTIONS",
    "REVERIFY_RESOURCES",
    "EXPORT_DIAG_BUNDLE",
    "OPEN_OFFICIAL_DOC",
    "RETRY_RUN",
    "NONE",
)
VALID_ACTION_TYPE_SET = frozenset(VALID_ACTION_TYPES)
VALID_HELP_SCENE_ACTION_SET = VALID_ACTION_TYPE_SET | frozenset({"OPEN_WIZARD"})

VALID_SEVERITIES = frozenset({"info", "warn", "error", "critical"})

# 与 Kotlin 端错误码真源目录一一对应（严格校验 87 码 + 78 userHintKey + 29 nextActionKey）
KOTLIN_CATALOG_FILES: tuple[str, ...] = (
    "core/src/main/kotlin/io/github/huanxin886/petitmeow/core/logging/ObservabilitySchema.kt",
    "core/src/main/kotlin/io/github/huanxin886/petitmeow/core/logging/CrossEndErrorCodes.kt",
    "core/src/main/kotlin/io/github/huanxin886/petitmeow/core/storage/StorageErrorCode.kt",
    "core/src/main/kotlin/io/github/huanxin886/petitmeow/core/pi/PiPipelineDeepMerger.kt",
)

EN_GROUP_LABELS: dict[str, str] = {
    "game_control": "Game Lifecycle",
    "routine": "Daily Claims & Routine",
    "periodic": "Auto Fishing",
    "gathering": "Gathering & Beachcombing",
    "crafting": "Crafting & Rhythm",
    "mapping": "Map & Utilities",
    "assist": "Exploration Assist",
    "developer": "Developer & Diagnostics",
}

ZH_MATURITY_LABELS: dict[str, str] = {
    "stable": "稳定",
    "new": "新增",
    "experimental": "实验性",
}

EN_MATURITY_LABELS: dict[str, str] = {
    "stable": "stable",
    "new": "new",
    "experimental": "experimental",
}

URL_PATTERN = re.compile(r"https?://", re.IGNORECASE)
SLUG_PATTERN = re.compile(r"^[a-z0-9][a-z0-9/_-]*$")
CONST_VAL_RE = re.compile(r'\bconst\s+val\s+([A-Za-z_][A-Za-z0-9_]*)\s*=\s*"([^"]+)"')
OBS_KEY_RE = re.compile(r"^obs_[a-z0-9_]+$")


@dataclass(frozen=True)
class KotlinErrorMeta:
    code: str
    stage: str
    module: str
    retry_policy: str
    user_hint_key: str
    next_action_key: str
    source_file: str


@dataclass(frozen=True)
class KotlinCatalogSnapshot:
    entries: dict[str, KotlinErrorMeta]
    fallback_user_hint_key: str
    fallback_next_action_key: str

    @property
    def all_user_hint_keys(self) -> set[str]:
        keys = {m.user_hint_key for m in self.entries.values()}
        keys.add(self.fallback_user_hint_key)
        return keys

    @property
    def all_next_action_keys(self) -> set[str]:
        keys = {m.next_action_key for m in self.entries.values()}
        keys.add(self.fallback_next_action_key)
        return keys


def _extract_balanced_call(text: str, marker: str, start_idx: int) -> tuple[str | None, int]:
    """从 start_idx 起精确查找 `marker(...)` 构造函数调用，返回成对括号内参数体及结束下标。"""
    pattern = re.compile(rf"\b{re.escape(marker)}\s*\(")
    m = pattern.search(text, start_idx)
    if not m:
        return None, -1
    open_paren = m.end() - 1
    depth = 0
    in_string = False
    escaped = False
    for idx in range(open_paren, len(text)):
        ch = text[idx]
        if in_string:
            if escaped:
                escaped = False
            elif ch == "\\":
                escaped = True
            elif ch == '"':
                in_string = False
            continue
        if ch == '"':
            in_string = True
        elif ch == "(":
            depth += 1
        elif ch == ")":
            depth -= 1
            if depth == 0:
                return text[open_paren + 1 : idx], idx + 1
    return None, -1


def _extract_named_arg(body: str, arg_name: str) -> str:
    m = re.search(rf'\b{re.escape(arg_name)}\s*=\s*("(?:\\.|[^"\\])*"|[^\n,)]+)', body)
    if not m:
        raise ValueError(f"ErrorCodeMeta 缺少字段 {arg_name!r}: {body[:120]!r}")
    return m.group(1).strip()


def _resolve_string_or_const(raw_expr: str, consts: dict[str, str], source_file: str) -> str:
    if len(raw_expr) >= 2 and raw_expr[0] == '"' and raw_expr[-1] == '"':
        return raw_expr[1:-1]
    ident = raw_expr.split(".")[-1]
    if ident in consts:
        return consts[ident]
    raise ValueError(f"无法解析 {source_file} 中的常量引用: {raw_expr!r}")


def extract_kotlin_observability_catalog(repo_root: Path) -> KotlinCatalogSnapshot:
    """从 4 份 Kotlin 错误码源码提取权威 catalog（87 码 + 未知兜底键）。"""
    entries: dict[str, KotlinErrorMeta] = {}
    fallback_hint: str | None = None
    fallback_action: str | None = None

    for rel in KOTLIN_CATALOG_FILES:
        path = repo_root / rel
        if not path.is_file():
            raise ValueError(f"缺少 Kotlin 错误码真源文件: {rel}")
        src = path.read_text(encoding="utf-8")
        consts = dict(CONST_VAL_RE.findall(src))

        cursor = 0
        while True:
            body, next_pos = _extract_balanced_call(src, "ErrorCodeMeta", cursor)
            if body is None:
                break
            cursor = next_pos
            # 跳过 data class ErrorCodeMeta(...) 声明自身
            if "val code:" in body:
                continue
            raw_code = _extract_named_arg(body, "code")
            code = _resolve_string_or_const(raw_code, consts, rel)
            stage = _resolve_string_or_const(_extract_named_arg(body, "stage"), consts, rel)
            module = _resolve_string_or_const(_extract_named_arg(body, "module"), consts, rel)
            retry_raw = _extract_named_arg(body, "retryPolicy")
            retry_policy = retry_raw.split(".")[-1].strip()
            hint_key = _resolve_string_or_const(_extract_named_arg(body, "userHintKey"), consts, rel)
            action_key = _resolve_string_or_const(_extract_named_arg(body, "nextActionKey"), consts, rel)
            if code in entries:
                raise ValueError(f"Kotlin catalog 存在重复错误码 {code!r} ({rel} 与 {entries[code].source_file})")
            entries[code] = KotlinErrorMeta(
                code=code,
                stage=stage,
                module=module,
                retry_policy=retry_policy,
                user_hint_key=hint_key,
                next_action_key=action_key,
                source_file=rel,
            )

        if rel.endswith("ObservabilitySchema.kt"):
            desc_cursor = 0
            while True:
                desc_body, next_pos = _extract_balanced_call(src, "ErrorCodeDescriptor", desc_cursor)
                if desc_body is None:
                    break
                desc_cursor = next_pos
                if "val code:" in desc_body:
                    continue
                if "known = false" in desc_body:
                    fallback_hint = _resolve_string_or_const(
                        _extract_named_arg(desc_body, "userHintKey"), consts, rel
                    )
                    fallback_action = _resolve_string_or_const(
                        _extract_named_arg(desc_body, "nextActionKey"), consts, rel
                    )

    if not entries:
        raise ValueError("未从 Kotlin 源码提取到任何 ErrorCodeMeta 条目")
    if not fallback_hint or not fallback_action:
        raise ValueError("未从 ObservabilitySchema.kt 提取到未知码兜底 userHintKey / nextActionKey")

    return KotlinCatalogSnapshot(
        entries=entries,
        fallback_user_hint_key=fallback_hint,
        fallback_next_action_key=fallback_action,
    )


def _assert_no_urls(obj: Any, path: str) -> None:
    """递归拒绝任意 http:// 或 https:// 外链，守住 Gate 5 与离线资源包安全边界。"""
    if isinstance(obj, dict):
        for k, v in obj.items():
            child = f"{path}.{k}" if path else str(k)
            if isinstance(k, str) and URL_PATTERN.search(k):
                raise ValueError(f"禁止在键名中包含 http(s):// URL: {child}")
            _assert_no_urls(v, child)
    elif isinstance(obj, list):
        for idx, item in enumerate(obj):
            _assert_no_urls(item, f"{path}[{idx}]")
    elif isinstance(obj, str):
        if URL_PATTERN.search(obj):
            raise ValueError(f"禁止包含 http(s):// URL: {path}")


def _load_json_no_bom(path: Path) -> Any:
    raw = path.read_bytes()
    if raw.startswith(b"\xef\xbb\xbf"):
        raise ValueError(f"禁止 UTF-8 BOM: {path}")
    return json.loads(raw.decode("utf-8"))


def _validate_locale_copy(
    copy_obj: Any,
    *,
    code: str,
    lang: str,
    require_action_label: bool,
    require_steps: bool,
) -> dict[str, Any]:
    if not isinstance(copy_obj, dict):
        raise ValueError(f"错误码 {code} 缺少 {lang} 对象")
    title = copy_obj.get("title")
    hint = copy_obj.get("hint")
    cause = copy_obj.get("cause")
    next_action_label = copy_obj.get("nextActionLabel", "")
    steps = copy_obj.get("steps")

    for field_name, val in (("title", title), ("hint", hint), ("cause", cause)):
        if not isinstance(val, str) or not val.strip():
            raise ValueError(f"错误码 {code}.{lang}.{field_name} 必须为非空字符串")
    if not isinstance(next_action_label, str):
        raise ValueError(f"错误码 {code}.{lang}.nextActionLabel 必须为字符串")
    if require_action_label and not next_action_label.strip():
        raise ValueError(f"错误码 {code}.{lang}.nextActionLabel 不能为空")
    if not isinstance(steps, list) or any(not isinstance(s, str) or not s.strip() for s in steps):
        raise ValueError(f"错误码 {code}.{lang}.steps 必须为非空字符串列表")
    if require_steps and not steps:
        raise ValueError(f"错误码 {code}.{lang}.steps 至少包含 1 条排查步骤")

    return {
        "title": title.strip(),
        "hint": hint.strip(),
        "nextActionLabel": next_action_label.strip(),
        "cause": cause.strip(),
        "steps": [s.strip() for s in steps],
    }


def load_and_validate_errors(
    errors_dir: Path,
    kotlin_catalog: KotlinCatalogSnapshot,
) -> tuple[list[dict[str, Any]], dict[str, tuple[str, str]], dict[str, tuple[str, str]]]:
    """加载并严格校验 `config/docs_src/errors/*.json`，返回规范化错误列表及 obs_* 双语映射。"""
    if not errors_dir.is_dir():
        raise ValueError(f"缺少错误码词典目录: {errors_dir}")

    json_files = sorted(errors_dir.glob("*.json"))
    if not json_files:
        raise ValueError(f"错误码词典目录为空: {errors_dir}")

    domain_rank = {name: idx for idx, name in enumerate(DOMAIN_ORDER)}

    def _file_sort_key(p: Path) -> tuple[int, str]:
        return (domain_rank.get(p.stem, len(DOMAIN_ORDER)), p.name)

    normalized_entries: list[dict[str, Any]] = []
    seen_codes: set[str] = set()
    hint_strings: dict[str, tuple[str, str]] = {}
    hint_owners: dict[str, str] = {}
    action_strings: dict[str, tuple[str, str]] = {}
    action_owners: dict[str, str] = {}

    for json_path in sorted(json_files, key=_file_sort_key):
        doc = _load_json_no_bom(json_path)
        _assert_no_urls(doc, json_path.name)
        if not isinstance(doc, dict):
            raise ValueError(f"{json_path.name}: 顶层必须为 JSON 对象")
        if doc.get("schema_version") != SCHEMA_VERSION:
            raise ValueError(f"{json_path.name}: schema_version 必须为 {SCHEMA_VERSION}")
        domain = str(doc.get("domain", "")).strip()
        if not domain:
            raise ValueError(f"{json_path.name}: 缺少 domain 字段")
        raw_entries = doc.get("entries")
        if not isinstance(raw_entries, list) or not raw_entries:
            raise ValueError(f"{json_path.name}: entries 必须为非空数组")

        for raw in raw_entries:
            if not isinstance(raw, dict):
                raise ValueError(f"{json_path.name}: entries 元素必须为对象")
            code = str(raw.get("code", "")).strip()
            if not code:
                raise ValueError(f"{json_path.name}: 存在缺少 code 的条目")
            if code in seen_codes:
                raise ValueError(f"错误码重复定义: {code} ({json_path.name})")
            seen_codes.add(code)

            source = str(raw.get("source", "")).strip()
            if not source:
                raise ValueError(f"错误码 {code}: 缺少 source 字段")

            severity = str(raw.get("severity", "")).strip().lower()
            if severity == "warning":
                severity = "warn"
            if severity not in VALID_SEVERITIES:
                raise ValueError(
                    f"错误码 {code}: 非法 severity={severity!r}，允许 {sorted(VALID_SEVERITIES)}"
                )

            action_type = str(raw.get("actionType", "")).strip()
            if action_type not in VALID_ACTION_TYPE_SET:
                raise ValueError(
                    f"错误码 {code}: 非法 actionType={action_type!r}，允许 {list(VALID_ACTION_TYPES)}"
                )

            action_target = str(raw.get("actionTarget", "")).strip()
            doc_slug = str(raw.get("docSlug", "")).strip()
            if not doc_slug or ".." in doc_slug or not SLUG_PATTERN.fullmatch(doc_slug):
                raise ValueError(f"错误码 {code}: 非法相对 docSlug={doc_slug!r}")

            user_hint_key = str(raw.get("userHintKey", "")).strip()
            next_action_key = str(raw.get("nextActionKey", "")).strip()

            kt_meta = kotlin_catalog.entries.get(code)
            if kt_meta is not None:
                if user_hint_key != kt_meta.user_hint_key:
                    raise ValueError(
                        f"错误码 {code}: userHintKey={user_hint_key!r} 与 Kotlin 源码 "
                        f"{kt_meta.user_hint_key!r} ({kt_meta.source_file}) 不一致"
                    )
                if next_action_key != kt_meta.next_action_key:
                    raise ValueError(
                        f"错误码 {code}: nextActionKey={next_action_key!r} 与 Kotlin 源码 "
                        f"{kt_meta.next_action_key!r} ({kt_meta.source_file}) 不一致"
                    )
                stage = kt_meta.stage
                module = kt_meta.module
                retry_policy = kt_meta.retry_policy
            elif code == "UNKNOWN" or user_hint_key == kotlin_catalog.fallback_user_hint_key:
                if user_hint_key != kotlin_catalog.fallback_user_hint_key:
                    raise ValueError(
                        f"错误码 {code}: 未知兜底 userHintKey 必须为 {kotlin_catalog.fallback_user_hint_key!r}"
                    )
                if next_action_key != kotlin_catalog.fallback_next_action_key:
                    raise ValueError(
                        f"错误码 {code}: 未知兜底 nextActionKey 必须为 {kotlin_catalog.fallback_next_action_key!r}"
                    )
                stage = str(raw.get("stage", "unknown")).strip() or "unknown"
                module = str(raw.get("module", "unknown")).strip() or "unknown"
                retry_policy = str(raw.get("retryPolicy", "NO_RETRY")).strip() or "NO_RETRY"
            else:
                if user_hint_key and not OBS_KEY_RE.fullmatch(user_hint_key):
                    raise ValueError(f"错误码 {code}: 非法 userHintKey={user_hint_key!r}")
                if next_action_key and not OBS_KEY_RE.fullmatch(next_action_key):
                    raise ValueError(f"错误码 {code}: 非法 nextActionKey={next_action_key!r}")
                stage = str(raw.get("stage", domain)).strip() or domain
                module = str(raw.get("module", source)).strip() or source
                retry_policy = str(raw.get("retryPolicy", "USER_ACTION_REQUIRED")).strip() or "USER_ACTION_REQUIRED"

            need_label = (bool(next_action_key) and next_action_key != "obs_action_none") or action_type != "NONE"
            need_steps = not (severity == "info" and action_type == "NONE")
            zh_copy = _validate_locale_copy(
                raw.get("zh"),
                code=code,
                lang="zh",
                require_action_label=need_label,
                require_steps=need_steps,
            )
            en_copy = _validate_locale_copy(
                raw.get("en"),
                code=code,
                lang="en",
                require_action_label=need_label,
                require_steps=need_steps,
            )

            if user_hint_key:
                pair = (zh_copy["hint"], en_copy["hint"])
                if user_hint_key in hint_strings and hint_strings[user_hint_key] != pair:
                    raise ValueError(
                        f"共享 userHintKey={user_hint_key!r} 文案冲突: "
                        f"{hint_owners[user_hint_key]}={hint_strings[user_hint_key]!r} vs {code}={pair!r}"
                    )
                hint_strings[user_hint_key] = pair
                hint_owners.setdefault(user_hint_key, code)

            if next_action_key:
                pair = (zh_copy["nextActionLabel"], en_copy["nextActionLabel"])
                if next_action_key in action_strings and action_strings[next_action_key] != pair:
                    raise ValueError(
                        f"共享 nextActionKey={next_action_key!r} 文案冲突: "
                        f"{action_owners[next_action_key]}={action_strings[next_action_key]!r} vs {code}={pair!r}"
                    )
                action_strings[next_action_key] = pair
                action_owners.setdefault(next_action_key, code)

            normalized_entries.append(
                {
                    "code": code,
                    "domain": domain,
                    "source": source,
                    "severity": severity,
                    "stage": stage,
                    "module": module,
                    "retryPolicy": retry_policy,
                    "userHintKey": user_hint_key,
                    "nextActionKey": next_action_key,
                    "actionType": action_type,
                    "actionTarget": action_target,
                    "docSlug": doc_slug,
                    "zh": zh_copy,
                    "en": en_copy,
                }
            )

    missing_codes = sorted(set(kotlin_catalog.entries) - seen_codes)
    if missing_codes:
        raise ValueError(
            f"词典缺少 {len(missing_codes)} 个 ObservabilityErrorCode: {missing_codes[:10]}"
        )

    missing_hints = sorted(kotlin_catalog.all_user_hint_keys - set(hint_strings))
    if missing_hints:
        raise ValueError(f"词典缺少 {len(missing_hints)} 个 userHintKey: {missing_hints[:10]}")

    missing_actions = sorted(kotlin_catalog.all_next_action_keys - set(action_strings))
    if missing_actions:
        raise ValueError(f"词典缺少 {len(missing_actions)} 个 nextActionKey: {missing_actions[:10]}")

    # 仅保留 Kotlin catalog 与兜底声明的 obs_* 键进入 Android XML / ObsErrorStrings.kt
    # 防止 precheck_and_visit 意外污染 obs_* 命名空间
    extra_hints = sorted(set(hint_strings) - kotlin_catalog.all_user_hint_keys)
    extra_actions = sorted(set(action_strings) - kotlin_catalog.all_next_action_keys)
    if extra_hints or extra_actions:
        raise ValueError(
            f"词典包含未在 Kotlin catalog 声明的 obs_* 键: hints={extra_hints}, actions={extra_actions}"
        )

    # 确定性排序：先按域顺序，再按 code 字典序（UNKNOWN 置 runtime 末尾）
    def _entry_sort_key(e: dict[str, Any]) -> tuple[int, int, str]:
        return (
            domain_rank.get(e["domain"], len(DOMAIN_ORDER)),
            1 if e["code"] == "UNKNOWN" else 0,
            e["code"],
        )

    normalized_entries.sort(key=_entry_sort_key)
    return normalized_entries, hint_strings, action_strings


def escape_android_xml_string(text: str) -> tuple[str, bool]:
    """按 Android aapt2 规则转义字符串资源文本，返回 `(escaped, needs_formatted_false)`。"""
    cleaned = text.replace("\r\n", "\n").replace("\r", "\n")
    needs_formatted_false = "%" in cleaned

    out_chars: list[str] = []
    for idx, ch in enumerate(cleaned):
        if idx == 0 and ch in ("@", "?"):
            out_chars.append("\\" + ch)
        elif ch == "\\":
            out_chars.append("\\\\")
        elif ch == "\n":
            out_chars.append("\\n")
        elif ch == "\t":
            out_chars.append("\\t")
        elif ch == "'":
            out_chars.append("\\'")
        elif ch == '"':
            out_chars.append('\\"')
        elif ch == "&":
            out_chars.append("&amp;")
        elif ch == "<":
            out_chars.append("&lt;")
        elif ch == ">":
            out_chars.append("&gt;")
        else:
            out_chars.append(ch)
    return "".join(out_chars), needs_formatted_false


def render_obs_strings_xml(
    hint_strings: dict[str, tuple[str, str]],
    action_strings: dict[str, tuple[str, str]],
    *,
    lang: str,
) -> str:
    """确定性生成 `strings_obs_generated.xml`（zh / en）。"""
    lang_idx = 0 if lang == "zh" else 1
    lines = [
        '<?xml version="1.0" encoding="utf-8"?>',
        "<!-- Generated by scripts/build_docs_ssot.py from config/docs_src/errors/*.json. Do not edit manually. -->",
        "<resources>",
    ]
    for key in sorted(hint_strings):
        escaped, no_fmt = escape_android_xml_string(hint_strings[key][lang_idx])
        fmt_attr = ' formatted="false"' if no_fmt else ""
        lines.append(f'    <string name="{key}"{fmt_attr}>{escaped}</string>')
    for key in sorted(action_strings):
        escaped, no_fmt = escape_android_xml_string(action_strings[key][lang_idx])
        fmt_attr = ' formatted="false"' if no_fmt else ""
        lines.append(f'    <string name="{key}"{fmt_attr}>{escaped}</string>')
    lines.append("</resources>")
    return "\n".join(lines) + "\n"


def _kt_quote(value: str) -> str:
    escaped = (
        value.replace("\\", "\\\\")
        .replace('"', '\\"')
        .replace("$", "\\$")
        .replace("\n", "\\n")
    )
    return f'"{escaped}"'


def render_obs_error_strings_kt(
    entries: list[dict[str, Any]],
    hint_keys: list[str],
    action_keys: list[str],
    kotlin_catalog: KotlinCatalogSnapshot,
) -> str:
    """生成编译期强类型 `ObsErrorStrings.kt`（零反射、100% 免疫 R8 isShrinkResources 裁剪）。"""
    action_votes_by_key: dict[str, Counter[str]] = {k: Counter() for k in action_keys}
    for entry in entries:
        nk = entry["nextActionKey"]
        if nk and nk in action_votes_by_key:
            action_votes_by_key[nk][entry["actionType"]] += 1

    action_by_next_key: dict[str, str] = {}
    for key in sorted(action_keys):
        votes = action_votes_by_key[key]
        if not votes:
            action_by_next_key[key] = "NONE"
        else:
            # 最高票胜出，平票按 VALID_ACTION_TYPES 顺序确定性打破
            best = max(
                votes.items(),
                key=lambda kv: (kv[1], -VALID_ACTION_TYPES.index(kv[0])),
            )[0]
            action_by_next_key[key] = best

    entries_by_code = sorted(entries, key=lambda e: e["code"])
    target_entries = [e for e in entries_by_code if e["actionTarget"]]
    non_default_slug_entries = [e for e in entries_by_code if e["docSlug"] != "troubleshooting"]

    lines: list[str] = [
        "// Generated by scripts/build_docs_ssot.py from config/docs_src/errors/*.json. Do not edit manually.",
        "package com.aliothmoon.maafw.diagnostics",
        "",
        "import androidx.annotation.StringRes",
        "import com.aliothmoon.maafw.R",
        "import io.github.huanxin886.petitmeow.core.logging.ObservabilityErrorCode",
        "",
        "/**",
        " * 封闭诊断自愈动作枚举：与 `config/docs_src/errors` 目录下的 `actionType` 严格 1:1 对齐。",
        " */",
        "enum class DiagnosticAction {",
    ]
    for idx, act in enumerate(VALID_ACTION_TYPES):
        suffix = ";" if idx == len(VALID_ACTION_TYPES) - 1 else ","
        lines.append(f"    {act}{suffix}")

    lines.extend(
        [
            "}",
            "",
            "/**",
            " * 单个结构化错误码的强类型本地化资源与自愈动作绑定。",
            " */",
            "data class ObsErrorBinding(",
            "    val code: String,",
            "    @param:StringRes val userHintRes: Int,",
            "    @param:StringRes val nextActionRes: Int,",
            "    val action: DiagnosticAction,",
            "    val actionTarget: String,",
            "    val docSlug: String,",
            ")",
            "",
            "/**",
            " * 编译期强类型 `obs_*` 字符串资源静态映射表。",
            " *",
            " * 严禁通过反射按名称动态查表：Release 构建开启 R8 `isShrinkResources = true`，",
            " * 所有 `R.string.obs_*` 必须经由本对象的静态 `when` 分支显式引用才能 100% 保活。",
            " */",
            "object ObsErrorStrings {",
            '    const val OFFICIAL_DOCS_ORIGIN: String = "https://petitmeow.cn"',
            '    const val DEFAULT_DOC_SLUG: String = "troubleshooting"',
            "",
            "    private val SAFE_SLUG_REGEX = Regex(\"^[a-z0-9][a-z0-9/_-]*$\")",
            "    private val SAFE_CODE_REGEX = Regex(\"^[A-Za-z0-9_.-]+$\")",
            "",
            "    @StringRes",
            "    fun userHintResOrNull(userHintKey: String?): Int? = when (userHintKey) {",
        ]
    )
    for key in sorted(hint_keys):
        lines.append(f"        {_kt_quote(key)} -> R.string.{key}")
    lines.extend(
        [
            "        else -> null",
            "    }",
            "",
            "    @StringRes",
            f"    fun userHintRes(userHintKey: String?): Int = userHintResOrNull(userHintKey) ?: R.string.{kotlin_catalog.fallback_user_hint_key}",
            "",
            "    @StringRes",
            "    fun nextActionResOrNull(nextActionKey: String?): Int? = when (nextActionKey) {",
        ]
    )
    for key in sorted(action_keys):
        lines.append(f"        {_kt_quote(key)} -> R.string.{key}")
    lines.extend(
        [
            "        else -> null",
            "    }",
            "",
            "    @StringRes",
            f"    fun nextActionRes(nextActionKey: String?): Int = nextActionResOrNull(nextActionKey) ?: R.string.{kotlin_catalog.fallback_next_action_key}",
            "",
            "    fun actionForErrorCode(errorCode: String?): DiagnosticAction = when (errorCode?.trim()) {",
        ]
    )
    for entry in entries_by_code:
        lines.append(f"        {_kt_quote(entry['code'])} -> DiagnosticAction.{entry['actionType']}")
    lines.extend(
        [
            "        else -> DiagnosticAction.EXPORT_DIAG_BUNDLE",
            "    }",
            "",
            "    fun actionForNextActionKey(nextActionKey: String?): DiagnosticAction = when (nextActionKey?.trim()) {",
        ]
    )
    for key in sorted(action_keys):
        lines.append(f"        {_kt_quote(key)} -> DiagnosticAction.{action_by_next_key[key]}")
    lines.extend(
        [
            "        else -> DiagnosticAction.EXPORT_DIAG_BUNDLE",
            "    }",
            "",
        ]
    )
    if target_entries:
        lines.append("    fun actionTargetForErrorCode(errorCode: String?): String = when (errorCode?.trim()) {")
        for entry in target_entries:
            lines.append(f"        {_kt_quote(entry['code'])} -> {_kt_quote(entry['actionTarget'])}")
        lines.extend(['        else -> ""', "    }", ""])
    else:
        lines.extend(['    fun actionTargetForErrorCode(errorCode: String?): String = ""', ""])

    if non_default_slug_entries:
        lines.append("    fun docSlugForErrorCode(errorCode: String?): String = when (errorCode?.trim()) {")
        for entry in non_default_slug_entries:
            lines.append(f"        {_kt_quote(entry['code'])} -> {_kt_quote(entry['docSlug'])}")
        lines.extend(["        else -> DEFAULT_DOC_SLUG", "    }", ""])
    else:
        lines.extend(["    fun docSlugForErrorCode(errorCode: String?): String = DEFAULT_DOC_SLUG", ""])

    lines.extend(
        [
            "    /** 精确解析已知 `ObservabilityErrorCode` 的本地化资源与自愈动作；未知码返回 null。 */",
            "    fun resolve(errorCode: String?): ObsErrorBinding? {",
            "        val meta = ObservabilityErrorCode.lookup(errorCode) ?: return null",
            "        return ObsErrorBinding(",
            "            code = meta.code,",
            "            userHintRes = userHintRes(meta.userHintKey),",
            "            nextActionRes = nextActionRes(meta.nextActionKey),",
            "            action = actionForErrorCode(meta.code),",
            "            actionTarget = actionTargetForErrorCode(meta.code),",
            "            docSlug = docSlugForErrorCode(meta.code),",
            "        )",
            "    }",
            "",
            "    /** 解析任意错误码：已知码返回精确绑定，未知码返回 `obs_err_unknown` 兜底绑定。 */",
            "    fun resolveOrUnknown(errorCode: String?): ObsErrorBinding {",
            "        val normalized = errorCode?.trim()?.takeIf(String::isNotEmpty) ?: \"UNKNOWN\"",
            "        return resolve(normalized) ?: ObsErrorBinding(",
            "            code = normalized,",
            f"            userHintRes = R.string.{kotlin_catalog.fallback_user_hint_key},",
            f"            nextActionRes = R.string.{kotlin_catalog.fallback_next_action_key},",
            "            action = actionForErrorCode(normalized),",
            "            actionTarget = actionTargetForErrorCode(normalized),",
            "            docSlug = docSlugForErrorCode(normalized),",
            "        )",
            "    }",
            "",
            "    /**",
            "     * 仅使用受信官方域名拼装错误码图文详解深链，严守 `interface.json` 与 `help_index.json` 无外链红线。",
            "     */",
            "    fun buildOfficialDocUrl(docSlug: String, errorCode: String, isEnglish: Boolean): String {",
            "        val cleanSlug = docSlug.trim().trim('/').takeIf { SAFE_SLUG_REGEX.matches(it) && \"..\" !in it }",
            "            ?: DEFAULT_DOC_SLUG",
            "        val cleanCode = errorCode.trim().takeIf { SAFE_CODE_REGEX.matches(it) } ?: \"UNKNOWN\"",
            "        val langPrefix = if (isEnglish) \"/en\" else \"\"",
            "        return \"$OFFICIAL_DOCS_ORIGIN$langPrefix/docs/$cleanSlug/#err-$cleanCode\"",
            "    }",
            "}",
        ]
    )
    return "\n".join(lines) + "\n"


def load_and_validate_workbenches(workbenches_dir: Path) -> tuple[list[dict[str, Any]], list[dict[str, Any]]]:
    """加载并严格校验 `config/docs_src/workbenches/workbenches.json` 与 `help_scenes.json`。

    两份文件存在时自动启用并强制执行零 URL、合法 slug、双语非空、英文零中文与 ID 唯一守门；
    尚未创建时返回空列表，保持向后兼容。
    """
    workbenches_out: list[dict[str, Any]] = []
    scenes_out: list[dict[str, Any]] = []
    if not workbenches_dir.is_dir():
        return workbenches_out, scenes_out

    wb_path = workbenches_dir / "workbenches.json"
    if wb_path.is_file():
        doc = _load_json_no_bom(wb_path)
        _assert_no_urls(doc, wb_path.name)
        if not isinstance(doc, dict) or doc.get("schema_version") != SCHEMA_VERSION:
            raise ValueError(f"{wb_path.name}: 顶层必须为 schema_version == {SCHEMA_VERSION} 的 JSON 对象")
        raw_list = doc.get("workbenches")
        if not isinstance(raw_list, list) or not raw_list:
            raise ValueError(f"{wb_path.name}: workbenches 必须为非空数组")
        seen_ids: set[str] = set()
        for item in raw_list:
            if not isinstance(item, dict):
                raise ValueError(f"{wb_path.name}: workbenches 元素必须为对象")
            wb_id = str(item.get("id", "")).strip()
            if not wb_id or not ID_PATTERN.fullmatch(wb_id):
                raise ValueError(f"{wb_path.name}: 非法 workbench id={wb_id!r}")
            if wb_id in seen_ids:
                raise ValueError(f"{wb_path.name}: 重复 workbench id={wb_id!r}")
            seen_ids.add(wb_id)

            doc_slug = str(item.get("docSlug", "")).strip()
            if not doc_slug or ".." in doc_slug or not SLUG_PATTERN.fullmatch(doc_slug):
                raise ValueError(f"{wb_path.name}: workbench {wb_id} 非法 docSlug={doc_slug!r}")
            doc_anchor = str(item.get("docAnchor", "")).strip().lstrip("#")
            if doc_anchor and not ANCHOR_PATTERN.fullmatch(doc_anchor):
                raise ValueError(f"{wb_path.name}: workbench {wb_id} 非法 docAnchor={doc_anchor!r}")

            def _norm_wb_locale(lang_key: str) -> dict[str, Any]:
                raw_copy = item.get(lang_key)
                if not isinstance(raw_copy, dict):
                    raise ValueError(f"{wb_path.name}: workbench {wb_id} 缺少 {lang_key} 对象")
                title = raw_copy.get("title")
                summary = raw_copy.get("summary")
                steps = raw_copy.get("steps")
                pitfalls = raw_copy.get("pitfalls", [])
                if not isinstance(title, str) or not title.strip():
                    raise ValueError(f"{wb_path.name}: {wb_id}.{lang_key}.title 不能为空")
                if not isinstance(summary, str) or not summary.strip():
                    raise ValueError(f"{wb_path.name}: {wb_id}.{lang_key}.summary 不能为空")
                if not isinstance(steps, list) or not steps or any(not isinstance(s, str) or not s.strip() for s in steps):
                    raise ValueError(f"{wb_path.name}: {wb_id}.{lang_key}.steps 必须为非空字符串数组")
                if not isinstance(pitfalls, list) or any(not isinstance(s, str) or not s.strip() for s in pitfalls):
                    raise ValueError(f"{wb_path.name}: {wb_id}.{lang_key}.pitfalls 必须为字符串数组")
                out_copy = {
                    "title": title.strip(),
                    "summary": summary.strip(),
                    "steps": [s.strip() for s in steps],
                    "pitfalls": [s.strip() for s in pitfalls],
                }
                if lang_key == "en":
                    for text in [out_copy["title"], out_copy["summary"], *out_copy["steps"], *out_copy["pitfalls"]]:
                        if CJK_PATTERN.search(text):
                            raise ValueError(f"{wb_path.name}: {wb_id}.en 不得残留中文: {text!r}")
                return out_copy

            compact_wb: dict[str, Any] = {
                "id": wb_id,
                "docSlug": doc_slug,
                "zh": _norm_wb_locale("zh"),
                "en": _norm_wb_locale("en"),
            }
            if doc_anchor:
                compact_wb["docAnchor"] = doc_anchor
            workbenches_out.append(compact_wb)

    scenes_path = workbenches_dir / "help_scenes.json"
    if scenes_path.is_file():
        doc = _load_json_no_bom(scenes_path)
        _assert_no_urls(doc, scenes_path.name)
        if not isinstance(doc, dict) or doc.get("schema_version") != SCHEMA_VERSION:
            raise ValueError(f"{scenes_path.name}: 顶层必须为 schema_version == {SCHEMA_VERSION} 的 JSON 对象")
        raw_scenes = doc.get("help_scenes") if "help_scenes" in doc else doc.get("scenes")
        if not isinstance(raw_scenes, list) or not raw_scenes:
            raise ValueError(f"{scenes_path.name}: scenes / help_scenes 必须为非空数组")
        seen_scene_ids: set[str] = set()
        for item in raw_scenes:
            if not isinstance(item, dict):
                raise ValueError(f"{scenes_path.name}: scene 元素必须为对象")
            sc_id = str(item.get("id", "")).strip()
            if not sc_id or not ID_PATTERN.fullmatch(sc_id):
                raise ValueError(f"{scenes_path.name}: 非法 scene id={sc_id!r}")
            if sc_id in seen_scene_ids:
                raise ValueError(f"{scenes_path.name}: 重复 scene id={sc_id!r}")
            seen_scene_ids.add(sc_id)

            doc_slug = str(item.get("docSlug", "")).strip()
            if not doc_slug or ".." in doc_slug or not SLUG_PATTERN.fullmatch(doc_slug):
                raise ValueError(f"{scenes_path.name}: scene {sc_id} 非法 docSlug={doc_slug!r}")
            action_type = str(item.get("actionType", "NONE")).strip() or "NONE"
            if action_type not in VALID_HELP_SCENE_ACTION_SET:
                raise ValueError(
                    f"{scenes_path.name}: scene {sc_id} 非法 actionType={action_type!r}，"
                    f"允许 {sorted(VALID_HELP_SCENE_ACTION_SET)}"
                )

            def _norm_scene_locale(lang_key: str) -> dict[str, Any]:
                raw_copy = item.get(lang_key)
                if not isinstance(raw_copy, dict):
                    raise ValueError(f"{scenes_path.name}: scene {sc_id} 缺少 {lang_key} 对象")
                title = raw_copy.get("title")
                summary = raw_copy.get("summary")
                steps = raw_copy.get("steps")
                tips = raw_copy.get("tips", [])
                if not isinstance(title, str) or not title.strip():
                    raise ValueError(f"{scenes_path.name}: {sc_id}.{lang_key}.title 不能为空")
                if not isinstance(summary, str) or not summary.strip():
                    raise ValueError(f"{scenes_path.name}: {sc_id}.{lang_key}.summary 不能为空")
                if not isinstance(steps, list) or not steps or any(not isinstance(s, str) or not s.strip() for s in steps):
                    raise ValueError(f"{scenes_path.name}: {sc_id}.{lang_key}.steps 必须为非空字符串数组")
                if not isinstance(tips, list) or any(not isinstance(s, str) or not s.strip() for s in tips):
                    raise ValueError(f"{scenes_path.name}: {sc_id}.{lang_key}.tips 必须为字符串数组")
                out_copy = {
                    "title": title.strip(),
                    "summary": summary.strip(),
                    "steps": [s.strip() for s in steps],
                    "tips": [s.strip() for s in tips],
                }
                if lang_key == "en":
                    for text in [out_copy["title"], out_copy["summary"], *out_copy["steps"], *out_copy["tips"]]:
                        if CJK_PATTERN.search(text):
                            raise ValueError(f"{scenes_path.name}: {sc_id}.en 不得残留中文: {text!r}")
                return out_copy

            scenes_out.append(
                {
                    "id": sc_id,
                    "docSlug": doc_slug,
                    "actionType": action_type,
                    "zh": _norm_scene_locale("zh"),
                    "en": _norm_scene_locale("en"),
                }
            )

    return workbenches_out, scenes_out


def materialize_interface_for_lang(
    pi_root: Path,
    interface_doc: dict[str, Any],
    *,
    lang: str,
) -> dict[str, Any]:
    """若 `interface.json` 启用了 PI V2 `languages` + `$key`，按目标语言物化文本字段。"""
    languages = interface_doc.get("languages")
    if not isinstance(languages, dict) or not languages:
        return interface_doc

    def _norm(tag: str) -> str:
        return tag.lower().replace("_", "-")

    desired = "en" if lang == "en" else "zh-cn"
    selected_key = next((k for k in languages if _norm(k) == desired), None)
    if selected_key is None:
        prefix = desired.split("-", 1)[0]
        selected_key = next((k for k in languages if _norm(k).split("-", 1)[0] == prefix), None)
    if selected_key is None:
        selected_key = next(iter(languages))

    rel_path = str(languages[selected_key]).lstrip("./")
    locale_path = pi_root / rel_path
    if not locale_path.is_file():
        raise ValueError(f"interface.json languages[{selected_key!r}] 指向的翻译文件不存在: {locale_path}")
    locale_map = _load_json_no_bom(locale_path)
    if not isinstance(locale_map, dict):
        raise ValueError(f"翻译文件顶层必须为 JSON 对象: {locale_path}")

    def _walk(node: Any) -> Any:
        if isinstance(node, dict):
            return {k: _walk(v) for k, v in node.items()}
        if isinstance(node, list):
            return [_walk(item) for item in node]
        if isinstance(node, str) and node.startswith("$") and len(node) > 1:
            key = node[1:]
            if key not in locale_map:
                raise ValueError(f"翻译文件 {locale_path.name} 缺少 $key: {key}")
            return str(locale_map[key])
        return node

    return _walk(interface_doc)


def build_help_index_payload(
    *,
    interface_doc: dict[str, Any],
    manifest_doc: dict[str, Any],
    entries: list[dict[str, Any]],
    kotlin_catalog: KotlinCatalogSnapshot,
    workbenches: list[dict[str, Any]] | None = None,
    help_scenes: list[dict[str, Any]] | None = None,
) -> dict[str, Any]:
    """构建精简、剥离 `pipeline_override`、零外链且 gzip <= 48 KiB 的 `help_index.json`。

    设计说明：
    - `tasks[]`/`groups[]`/`presets[]` 仅保留结构化摘要与 `option_count`（不重复抄写 `interface.json`
      中已存在的完整任务长描述与 436 项选项列表）；
    - 对已编译入 `strings_obs_generated.xml` 的 88 条 `ObservabilityErrorCode`（`userHintKey` 非空），
      省略 `help_index.json` 内重复的 `zh.hint`/`en.hint`，由 App 走强类型 `R.string.obs_*` 读取、
      官网回退 `hint || cause`，消除 APK 重复体积并将实盘 gzip 严格压在 48 KiB 以内；
    - 纳入 `workbenches[]` 与 `help_scenes[]` 供全仓工作台 `?` 速查卡、L3 离线帮助中心与统一搜索消费。
    """
    tasks_raw: list[dict[str, Any]] = interface_doc.get("task", [])
    groups_raw: list[dict[str, Any]] = interface_doc.get("group", [])
    presets_raw: list[dict[str, Any]] = interface_doc.get("preset", [])
    options_raw: dict[str, Any] = interface_doc.get("option", {})

    group_counts: Counter[str] = Counter()
    tasks_out: list[dict[str, Any]] = []
    for task in tasks_raw:
        t_groups = [str(g) for g in task.get("group", [])]
        for g in t_groups:
            group_counts[g] += 1
        tasks_out.append(
            {
                "name": str(task["name"]),
                "label": str(task.get("label", task["name"])),
                "groups": t_groups,
                "maturity": str(task.get("maturity", "stable")),
                "option_count": len(task.get("option", [])),
                "docSlug": "reference",
            }
        )

    groups_out: list[dict[str, Any]] = []
    for grp in groups_raw:
        gname = str(grp["name"])
        groups_out.append(
            {
                "name": gname,
                "label": str(grp.get("label", gname)),
                "task_count": int(group_counts.get(gname, 0)),
            }
        )

    presets_out: list[dict[str, Any]] = []
    for preset in presets_raw:
        p_tasks = preset.get("task", [])
        presets_out.append(
            {
                "name": str(preset["name"]),
                "label": str(preset.get("label", preset["name"])),
                "enabled_tasks": [
                    str(pt["name"])
                    for pt in p_tasks
                    if isinstance(pt, dict) and "name" in pt and pt.get("enabled", True)
                ],
                "docSlug": "reference",
            }
        )

    errors_out: list[dict[str, Any]] = []
    for entry in entries:
        compact_entry: dict[str, Any] = {
            "code": entry["code"],
            "domain": entry["domain"],
            "source": entry["source"],
            "severity": entry["severity"],
            "actionType": entry["actionType"],
            "docSlug": entry["docSlug"],
        }
        if entry["userHintKey"]:
            compact_entry["userHintKey"] = entry["userHintKey"]
        if entry["nextActionKey"]:
            compact_entry["nextActionKey"] = entry["nextActionKey"]
        if entry["actionTarget"]:
            compact_entry["actionTarget"] = entry["actionTarget"]

        omit_hint = bool(entry["userHintKey"])
        for lang_key in ("zh", "en"):
            src_copy = entry[lang_key]
            compact_copy: dict[str, Any] = {
                "title": src_copy["title"],
                "cause": src_copy["cause"],
                "steps": src_copy["steps"],
            }
            if not omit_hint and src_copy["hint"]:
                compact_copy["hint"] = src_copy["hint"]
            if src_copy["nextActionLabel"]:
                compact_copy["nextActionLabel"] = src_copy["nextActionLabel"]
            compact_entry[lang_key] = compact_copy
        errors_out.append(compact_entry)

    workbenches_out = workbenches or []
    help_scenes_out = help_scenes or []
    mcp_obj = manifest_doc.get("mcp", {})
    payload = {
        "schema_version": SCHEMA_VERSION,
        "version": str(manifest_doc.get("version", interface_doc.get("version", ""))).strip(),
        "counts": {
            "tasks": len(tasks_out),
            "groups": len(groups_out),
            "presets": len(presets_out),
            "options": len(options_raw),
            "errors": len(errors_out),
            "observability_errors": len(kotlin_catalog.entries),
            "mcp_tools": int(mcp_obj.get("tools", 0)),
            "mcp_resources": int(mcp_obj.get("resources", 0)),
            "workbenches": len(workbenches_out),
            "help_scenes": len(help_scenes_out),
        },
        "groups": groups_out,
        "tasks": tasks_out,
        "presets": presets_out,
        "errors": errors_out,
        "workbenches": workbenches_out,
        "help_scenes": help_scenes_out,
    }
    _assert_no_urls(payload, "help_index.json")
    return payload


def render_help_index_json(payload: dict[str, Any]) -> str:
    """确定性序列化为紧缩 UTF-8 JSON（纯 LF、零 URL、gzip <= 48 KiB 强校验）。"""
    rendered = json.dumps(payload, ensure_ascii=False, separators=(",", ":")) + "\n"
    raw_bytes = rendered.encode("utf-8")
    if URL_PATTERN.search(rendered):
        raise ValueError("生成的 help_index.json 检测到非法 http(s):// 字符串")
    gz_bytes = gzip.compress(raw_bytes, compresslevel=9, mtime=0)
    if len(gz_bytes) > MAX_HELP_INDEX_GZIP_BYTES:
        raise ValueError(
            f"help_index.json gzip 体积超限: {len(gz_bytes)} B > {MAX_HELP_INDEX_GZIP_BYTES} B "
            f"(raw={len(raw_bytes)} B)"
        )
    return rendered


def _md_escape_cell(text: str) -> str:
    return text.replace("\r\n", " ").replace("\n", " ").replace("|", "\\|").strip()


def render_error_codes_md(
    entries: list[dict[str, Any]],
    *,
    version: str,
    kotlin_catalog: KotlinCatalogSnapshot,
    lang: str,
) -> str:
    """生成中/英文全量错误码速查参考文档（无 AI 腔、纯 LF、确定性锚点 `#err-<CODE>`）。"""
    is_zh = lang == "zh"
    by_domain: dict[str, list[dict[str, Any]]] = {}
    for entry in entries:
        by_domain.setdefault(entry["domain"], []).append(entry)

    ordered_domains = [d for d in DOMAIN_ORDER if d in by_domain] + sorted(
        d for d in by_domain if d not in DOMAIN_ORDER
    )

    lines: list[str] = [
        "<!-- Generated by scripts/build_docs_ssot.py. Do not edit manually. -->",
    ]
    if is_zh:
        lines.extend(
            [
                "[返回 README](../../../README.md) | [文档导航](../../README.md) | [任务与选项速查](tasks.md) | [English](../../en/reference/error-codes.md)",
                "",
                "# 错误码与离线排障速查",
                "",
                f"本文档由 `scripts/build_docs_ssot.py` 从 `config/docs_src/errors/*.json` 与 Kotlin 错误码目录自动生成（当前基线 `v{version}`），与 App 内「报错与排查」卡片及热更包 `help_index.json` 保持单源同步。",
                "",
                "## 覆盖统计",
                "",
                "| 统计项 | 数量 | 说明 |",
                "| :--- | :---: | :--- |",
                f"| 结构化观测错误码（`ObservabilityErrorCode`） | {len(kotlin_catalog.entries)} | 覆盖授权、显示、调度、存储、配置预检与跨端 C++ Agent |",
                f"| 本地化提示键 / 动作键（`obs_*`） | {len(kotlin_catalog.all_user_hint_keys)} / {len(kotlin_catalog.all_next_action_keys)} | 编译期静态绑定至 `ObsErrorStrings.kt`，离线可用 |",
                f"| 本页收录总条目 | {len(entries)} | 含 87 条观测码、未知码兜底及运行前预检/拜访失败码 |",
                "",
            ]
        )
    else:
        lines.extend(
            [
                "[README](../../../README.en.md) | [Docs Index](../../README.md) | [Tasks & Options Reference](tasks.md) | [简体中文](../../zh/reference/error-codes.md)",
                "",
                "# Error Codes & Offline Troubleshooting Reference",
                "",
                f"Generated by `scripts/build_docs_ssot.py` from `config/docs_src/errors/*.json` and the Kotlin error catalog (baseline `v{version}`). Kept in single-source sync with the in-app diagnostics sheet and `help_index.json`.",
                "",
                "## Coverage Summary",
                "",
                "| Metric | Count | Notes |",
                "| :--- | :---: | :--- |",
                f"| Structured observability codes (`ObservabilityErrorCode`) | {len(kotlin_catalog.entries)} | Covers auth, display, runner, storage, config precheck, and C++ Agent |",
                f"| Localized hint / action keys (`obs_*`) | {len(kotlin_catalog.all_user_hint_keys)} / {len(kotlin_catalog.all_next_action_keys)} | Statically bound in `ObsErrorStrings.kt`, available offline |",
                f"| Total entries on this page | {len(entries)} | Includes 87 catalog codes, `UNKNOWN` fallback, and precheck/visit codes |",
                "",
            ]
        )

    for domain in ordered_domains:
        domain_entries = by_domain[domain]
        title_zh, title_en = DOMAIN_TITLES.get(domain, (domain, domain))
        lines.append(f"## {title_zh if is_zh else title_en}")
        lines.append("")
        if is_zh:
            lines.append("| 错误码 | 标题 | 级别 | 快捷动作 | 说明 |")
            lines.append("| :--- | :--- | :---: | :--- | :--- |")
        else:
            lines.append("| Code | Title | Severity | Action | Summary |")
            lines.append("| :--- | :--- | :---: | :--- | :--- |")

        for e in domain_entries:
            copy_obj = e["zh"] if is_zh else e["en"]
            code = e["code"]
            lines.append(
                f"| [`{code}`](#err-{code}) | {_md_escape_cell(copy_obj['title'])} | "
                f"`{e['severity']}` | `{e['actionType']}` | {_md_escape_cell(copy_obj['hint'])} |"
            )
        lines.append("")

        for e in domain_entries:
            copy_obj = e["zh"] if is_zh else e["en"]
            code = e["code"]
            lines.append(f'<a id="err-{code}"></a>')
            lines.append("")
            lines.append(f"### `{code}` {copy_obj['title']}")
            lines.append("")
            if is_zh:
                lines.append(
                    f"- **来源 / 级别 / 策略**：`{e['source']}` / `{e['severity']}` / `{e['retryPolicy']}`"
                )
                lines.append(f"- **原因**：{copy_obj['cause']}")
                if copy_obj["nextActionLabel"]:
                    lines.append(f"- **建议动作**：{copy_obj['nextActionLabel']}（`{e['actionType']}`）")
                lines.append("- **排查步骤**：")
            else:
                lines.append(
                    f"- **Source / Severity / Retry**: `{e['source']}` / `{e['severity']}` / `{e['retryPolicy']}`"
                )
                lines.append(f"- **Cause**: {copy_obj['cause']}")
                if copy_obj["nextActionLabel"]:
                    lines.append(f"- **Suggested Action**: {copy_obj['nextActionLabel']} (`{e['actionType']}`)")
                lines.append("- **Steps**:")
            for idx, step in enumerate(copy_obj["steps"], start=1):
                lines.append(f"  {idx}. {step}")
            lines.append("")

    return "\n".join(lines).rstrip() + "\n"


def _collect_option_provenance(
    interface_src_dir: Path,
) -> tuple[
    dict[str, dict[str, Any]],
    dict[str, dict[str, Any]],
    dict[str, tuple[str, str]],
    Counter[str],
    Counter[str],
    dict[str, str],
]:
    """解析 `config/interface_src/` 中 32 个模板与 4 个套件及其派生选项映射与真实复用次数。"""
    meta = _load_json_no_bom(interface_src_dir / "meta.json")
    build_cfg = meta["$build"]
    tpl_doc = _load_json_no_bom(interface_src_dir / build_cfg["templates_file"])
    templates: dict[str, dict[str, Any]] = tpl_doc.get("templates", {})
    bundles: dict[str, dict[str, dict[str, Any]]] = tpl_doc.get("bundles", {})

    # option_name -> ("template" | "bundle", source_name)
    provenance: dict[str, tuple[str, str]] = {}
    template_usage: Counter[str] = Counter()
    bundle_usage: Counter[str] = Counter()
    template_sample_option: dict[str, str] = {}

    for rel_path in build_cfg["option_files"]:
        doc = _load_json_no_bom(interface_src_dir / rel_path)
        for key, value in doc.items():
            if key == "$bundles":
                for b_entry in value:
                    b_name = str(b_entry["bundle"])
                    prefix = str(b_entry["prefix"])
                    exclude = set(b_entry.get("exclude", []))
                    overrides: dict[str, Any] = b_entry.get("overrides", {})
                    for suffix, raw_member in bundles.get(b_name, {}).items():
                        if suffix in exclude:
                            continue
                        opt_name = f"{prefix}_{suffix}"
                        provenance[opt_name] = ("bundle", b_name)
                        bundle_usage[b_name] += 1
                        # 同步统计套件成员及覆写项内嵌的 `$use` 模板复用次数与样本选项
                        ov = overrides.get(suffix)
                        if isinstance(ov, dict) and "$use" in ov:
                            tpl_used = str(ov["$use"])
                            template_usage[tpl_used] += 1
                            template_sample_option.setdefault(tpl_used, opt_name)
                        elif isinstance(raw_member, dict) and "$use" in raw_member:
                            tpl_used = str(raw_member["$use"])
                            template_usage[tpl_used] += 1
                            template_sample_option.setdefault(tpl_used, opt_name)
            elif isinstance(value, dict) and "$use" in value:
                tpl_name = str(value["$use"])
                provenance[key] = ("template", tpl_name)
                template_usage[tpl_name] += 1
                template_sample_option.setdefault(tpl_name, key)

    return templates, bundles, provenance, template_usage, bundle_usage, template_sample_option


def _summarize_option_default(opt_def: dict[str, Any]) -> str:
    opt_type = opt_def.get("type", "")
    if opt_type in ("switch", "select"):
        default_case = str(opt_def.get("default_case", ""))
        for case in opt_def.get("cases", []):
            if str(case.get("name", "")) == default_case:
                return f"`{default_case}` ({case.get('label', default_case)})"
        return f"`{default_case}`" if default_case else "-"
    if opt_type == "input":
        inputs = opt_def.get("inputs", [])
        if not inputs:
            return "-"
        parts = [f"`{i.get('name', '')}={i.get('default', '')}`" for i in inputs]
        return ", ".join(parts)
    return "-"


def _summarize_option_choices(opt_def: dict[str, Any], *, is_zh: bool) -> str:
    opt_type = opt_def.get("type", "")
    if opt_type in ("switch", "select"):
        cases = opt_def.get("cases", [])
        names = [f"`{c.get('name', '')}`" for c in cases]
        return " / ".join(names)
    if opt_type == "input":
        inputs = opt_def.get("inputs", [])
        parts = [f"`{i.get('name', '')}` ({i.get('pipeline_type', 'string')})" for i in inputs]
        return ", ".join(parts) if parts else ("输入" if is_zh else "input")
    return "-"


def _collect_reachable_task_options(task: dict[str, Any], options_map: dict[str, Any]) -> list[str]:
    """按 DFS 收集单个任务直接及条件展开可达的全部选项名（保持声明顺序并去重）。"""
    ordered: list[str] = []
    seen: set[str] = set()

    def _visit(opt_name: str) -> None:
        if opt_name in seen or opt_name not in options_map:
            return
        seen.add(opt_name)
        ordered.append(opt_name)
        for case in options_map[opt_name].get("cases", []):
            for sub in case.get("option", []):
                _visit(str(sub))

    for root_opt in task.get("option", []):
        _visit(str(root_opt))
    return ordered


def render_tasks_reference_md(
    *,
    interface_doc: dict[str, Any],
    interface_src_dir: Path,
    version: str,
    lang: str,
) -> str:
    """按 8 分组 + 32 公共模板 + 4 套件去重归类，自动生成 63 任务 / 436 选项速查文档。"""
    is_zh = lang == "zh"
    templates, bundles, provenance, template_usage, bundle_usage, template_sample_option = _collect_option_provenance(
        interface_src_dir
    )
    tasks: list[dict[str, Any]] = interface_doc.get("task", [])
    groups: list[dict[str, Any]] = interface_doc.get("group", [])
    presets: list[dict[str, Any]] = interface_doc.get("preset", [])
    options_map: dict[str, Any] = interface_doc.get("option", {})
    global_options: list[str] = [str(x) for x in interface_doc.get("global_option", [])]

    lines: list[str] = [
        "<!-- Generated by scripts/build_docs_ssot.py. Do not edit manually. -->",
    ]
    if is_zh:
        lines.extend(
            [
                "[返回 README](../../../README.md) | [文档导航](../../README.md) | [错误码速查](error-codes.md) | [English](../../en/reference/tasks.md)",
                "",
                "# 任务、预设与参数速查",
                "",
                f"本文档由 `scripts/build_docs_ssot.py` 直接编译自 `resource/interface.json` 与 `config/interface_src/`（当前基线 `v{version}`）。公共参数已按 `options/templates.json` 中的 {len(templates)} 个公共模板与 {len(bundles)} 个参数套件自动去重归类。",
                "",
                "## 规模总览",
                "",
                "| 项目 | 数量 |",
                "| :--- | :---: |",
                f"| 自动化任务 | {len(tasks)} |",
                f"| 任务分组 | {len(groups)} |",
                f"| 一键预设 | {len(presets)} |",
                f"| 配置选项（含条件子项） | {len(options_map)} |",
                f"| 公共选项模板 / 参数套件 | {len(templates)} / {len(bundles)} |",
                "",
                "## 一键预设（8 套）",
                "",
                "| 预设 ID | 名称 | 默认启用任务 | 说明 |",
                "| :--- | :--- | :--- | :--- |",
            ]
        )
    else:
        lines.extend(
            [
                "[README](../../../README.en.md) | [Docs Index](../../README.md) | [Error Codes Reference](error-codes.md) | [简体中文](../../zh/reference/tasks.md)",
                "",
                "# Tasks, Presets & Options Reference",
                "",
                f"Generated by `scripts/build_docs_ssot.py` from `resource/interface.json` and `config/interface_src/` (baseline `v{version}`). Repeated option definitions are deduplicated into {len(templates)} shared templates and {len(bundles)} option suites from `options/templates.json`. PI V2 labels and descriptions below reflect the authoritative `resource/interface.json` entries.",
                "",
                "## Inventory Summary",
                "",
                "| Metric | Count |",
                "| :--- | :---: |",
                f"| Automation tasks | {len(tasks)} |",
                f"| Task groups | {len(groups)} |",
                f"| Built-in presets | {len(presets)} |",
                f"| Options (including conditional sub-options) | {len(options_map)} |",
                f"| Shared templates / option suites | {len(templates)} / {len(bundles)} |",
                "",
                "## Built-in Presets (8)",
                "",
                "| Preset ID | Label | Default Enabled Tasks | Description |",
                "| :--- | :--- | :--- | :--- |",
            ]
        )

    for preset in presets:
        enabled_names = [
            f"`{pt['name']}`"
            for pt in preset.get("task", [])
            if isinstance(pt, dict) and pt.get("enabled", True)
        ]
        lines.append(
            f"| `{preset['name']}` | {_md_escape_cell(str(preset.get('label', preset['name'])))} | "
            f"{', '.join(enabled_names) if enabled_names else '-'} | "
            f"{_md_escape_cell(str(preset.get('description', '')))} |"
        )
    lines.append("")

    # 全局选项
    if global_options:
        lines.append("## 全局选项" if is_zh else "## Global Options")
        lines.append("")
        if is_zh:
            lines.append("| 选项 ID | 名称 | 类型 | 默认值 | 说明 |")
            lines.append("| :--- | :--- | :---: | :--- | :--- |")
        else:
            lines.append("| Option ID | Label | Type | Default | Description |")
            lines.append("| :--- | :--- | :---: | :--- | :--- |")
        for gopt in global_options:
            opt_def = options_map.get(gopt, {})
            lines.append(
                f"| `{gopt}` | {_md_escape_cell(str(opt_def.get('label', gopt)))} | "
                f"`{opt_def.get('type', '-')}` | {_md_escape_cell(_summarize_option_default(opt_def))} | "
                f"{_md_escape_cell(str(opt_def.get('description', '')))} |"
            )
        lines.append("")

    # 32 公共模板 + 4 参数套件去重归类区
    if is_zh:
        lines.extend(
            [
                f"## 公共选项模板与参数套件（去重参考：{len(templates)} 模板 + {len(bundles)} 套件）",
                "",
                "多个任务复用的相同参数在下方统一列出，各任务小节仅列出引用标识与专属参数，避免重复抄表。",
                "",
                "### 公共参数套件（4 套）",
                "",
                "| 套件 ID | 成员后缀 | 实例化选项数 |",
                "| :--- | :--- | :---: |",
            ]
        )
    else:
        lines.extend(
            [
                f"## Shared Option Templates & Suites ({len(templates)} Templates + {len(bundles)} Suites)",
                "",
                "Shared options reused across multiple tasks are documented once below; per-task sections link back here and list only task-specific options.",
                "",
                "### Option Suites (4)",
                "",
                "| Suite ID | Member Suffixes | Instantiated Options |",
                "| :--- | :--- | :---: |",
            ]
        )
    for b_name in sorted(bundles):
        suffixes = ", ".join(f"`{s}`" for s in bundles[b_name].keys())
        lines.append(f"| `{b_name}` | {suffixes} | {bundle_usage.get(b_name, 0)} |")
    lines.append("")

    if is_zh:
        lines.extend(
            [
                f"### 公共单选项模板（{len(templates)} 个）",
                "",
                "| 模板 ID | 名称 | 类型 | 复用次数 | 说明 |",
                "| :--- | :--- | :---: | :---: | :--- |",
            ]
        )
    else:
        lines.extend(
            [
                f"### Shared Single-Option Templates ({len(templates)})",
                "",
                "| Template ID | Label | Type | Reuse Count | Description |",
                "| :--- | :--- | :---: | :---: | :--- |",
            ]
        )
    for tpl_name in sorted(templates):
        tpl = templates[tpl_name]
        kind = str(tpl.get("$kind", "select" if "cases" in tpl else "template"))
        label = str(tpl.get("label", tpl_name))
        desc = str(tpl.get("description", ""))
        if not desc and "$use" in tpl and tpl["$use"] in templates:
            parent = templates[tpl["$use"]]
            label = str(tpl.get("label", parent.get("label", tpl_name)))
            desc = str(parent.get("description", ""))
        sample_opt_name = template_sample_option.get(tpl_name)
        if not is_zh and sample_opt_name and sample_opt_name in options_map:
            sample_opt = options_map[sample_opt_name]
            if isinstance(sample_opt.get("label"), str) and sample_opt["label"]:
                label = sample_opt["label"]
            if isinstance(sample_opt.get("description"), str) and sample_opt["description"]:
                desc = sample_opt["description"]
        lines.append(
            f"| `{tpl_name}` | {_md_escape_cell(label)} | `{kind}` | "
            f"{template_usage.get(tpl_name, 0)} | {_md_escape_cell(desc)} |"
        )
    lines.append("")

    # 按 8 分组输出全量任务
    tasks_by_group: dict[str, list[dict[str, Any]]] = {str(g["name"]): [] for g in groups}
    for task in tasks:
        t_groups = task.get("group", [])
        target_group = str(t_groups[0]) if t_groups else "developer"
        tasks_by_group.setdefault(target_group, []).append(task)

    lines.append("## 任务分组明细（8 组 · 63 任务）" if is_zh else "## Tasks by Group (8 Groups · 63 Tasks)")
    lines.append("")

    for grp in groups:
        gname = str(grp["name"])
        glabel = str(grp.get("label", gname))
        gdesc = str(grp.get("description", "")).strip()
        group_tasks = tasks_by_group.get(gname, [])
        heading = (
            f"### {glabel}（`{gname}` · {len(group_tasks)} 项）"
            if is_zh
            else f"### {EN_GROUP_LABELS.get(gname, glabel)} (`{gname}` · {len(group_tasks)} tasks)"
        )
        lines.append(heading)
        lines.append("")
        if gdesc:
            lines.append(gdesc)
            lines.append("")

        if is_zh:
            lines.append("| 任务 ID | 名称 | 成熟度 | 选项数 | 说明 |")
            lines.append("| :--- | :--- | :---: | :---: | :--- |")
        else:
            lines.append("| Task ID | Label | Maturity | Options | Description |")
            lines.append("| :--- | :--- | :---: | :---: | :--- |")

        for task in group_tasks:
            tname = str(task["name"])
            maturity = str(task.get("maturity", "stable"))
            mat_label = (ZH_MATURITY_LABELS if is_zh else EN_MATURITY_LABELS).get(maturity, maturity)
            reachable = _collect_reachable_task_options(task, options_map)
            lines.append(
                f"| [`{tname}`](#task-{tname}) | {_md_escape_cell(str(task.get('label', tname)))} | "
                f"`{mat_label}` | {len(reachable)} | {_md_escape_cell(str(task.get('description', '')))} |"
            )
        lines.append("")

        for task in group_tasks:
            tname = str(task["name"])
            tlabel = str(task.get("label", tname))
            maturity = str(task.get("maturity", "stable"))
            reachable = _collect_reachable_task_options(task, options_map)
            shared_bundles_used: list[str] = []
            shared_templates_used: list[str] = []
            unique_opts: list[str] = []
            for opt_name in reachable:
                prov = provenance.get(opt_name)
                if prov is None:
                    unique_opts.append(opt_name)
                elif prov[0] == "bundle":
                    if prov[1] not in shared_bundles_used:
                        shared_bundles_used.append(prov[1])
                else:
                    if prov[1] not in shared_templates_used:
                        shared_templates_used.append(prov[1])

            lines.append(f'<a id="task-{tname}"></a>')
            lines.append("")
            lines.append(f"#### `{tname}` {tlabel}")
            lines.append("")
            if is_zh:
                lines.append(f"- **成熟度**：`{ZH_MATURITY_LABELS.get(maturity, maturity)}`（`{maturity}`）")
                lines.append(f"- **用途**：{str(task.get('description', '')).strip()}")
                if shared_bundles_used:
                    lines.append(
                        f"- **复用公共套件**：{', '.join(f'`{b}`' for b in shared_bundles_used)}"
                    )
                if shared_templates_used:
                    lines.append(
                        f"- **复用公共模板**：{', '.join(f'`{t}`' for t in shared_templates_used)}"
                    )
            else:
                lines.append(f"- **Maturity**: `{maturity}`")
                lines.append(f"- **Summary**: {str(task.get('description', '')).strip()}")
                if shared_bundles_used:
                    lines.append(
                        f"- **Shared Suites**: {', '.join(f'`{b}`' for b in shared_bundles_used)}"
                    )
                if shared_templates_used:
                    lines.append(
                        f"- **Shared Templates**: {', '.join(f'`{t}`' for t in shared_templates_used)}"
                    )
            lines.append("")

            if unique_opts:
                if is_zh:
                    lines.append("| 专属选项 ID | 名称 | 类型 | 默认值 | 可选值 / 字段 | 说明 |")
                    lines.append("| :--- | :--- | :---: | :--- | :--- | :--- |")
                else:
                    lines.append("| Task-Specific Option | Label | Type | Default | Choices / Fields | Description |")
                    lines.append("| :--- | :--- | :---: | :--- | :--- | :--- |")
                for opt_name in unique_opts:
                    opt_def = options_map[opt_name]
                    lines.append(
                        f"| `{opt_name}` | {_md_escape_cell(str(opt_def.get('label', opt_name)))} | "
                        f"`{opt_def.get('type', '-')}` | {_md_escape_cell(_summarize_option_default(opt_def))} | "
                        f"{_md_escape_cell(_summarize_option_choices(opt_def, is_zh=is_zh))} | "
                        f"{_md_escape_cell(str(opt_def.get('description', '')))} |"
                    )
                lines.append("")

    return "\n".join(lines).rstrip() + "\n"


def compile_ssot_outputs(
    repo_root: Path,
    *,
    errors_dir: Path | None = None,
    workbenches_dir: Path | None = None,
) -> tuple[dict[Path, str], dict[str, Any]]:
    """在内存中确定性编译全部 SSOT 产物，返回 `(path -> utf8_text, stats)`。"""
    resolved_errors_dir = errors_dir or (repo_root / "config" / "docs_src" / "errors")
    resolved_workbenches_dir = workbenches_dir or (repo_root / "config" / "docs_src" / "workbenches")
    kotlin_catalog = extract_kotlin_observability_catalog(repo_root)
    entries, hint_strings, action_strings = load_and_validate_errors(resolved_errors_dir, kotlin_catalog)
    workbenches, help_scenes = load_and_validate_workbenches(resolved_workbenches_dir)

    pi_root = repo_root / "resource"
    raw_interface_doc = _load_json_no_bom(pi_root / "interface.json")
    zh_interface_doc = materialize_interface_for_lang(pi_root, raw_interface_doc, lang="zh")
    en_interface_doc = materialize_interface_for_lang(pi_root, raw_interface_doc, lang="en")
    manifest_doc = _load_json_no_bom(pi_root / "manifest.json")
    interface_src_dir = repo_root / "config" / "interface_src"
    version = str(manifest_doc.get("version", zh_interface_doc.get("version", ""))).strip()

    xml_zh = render_obs_strings_xml(hint_strings, action_strings, lang="zh")
    xml_en = render_obs_strings_xml(hint_strings, action_strings, lang="en")
    obs_kt = render_obs_error_strings_kt(
        entries=entries,
        hint_keys=sorted(hint_strings),
        action_keys=sorted(action_strings),
        kotlin_catalog=kotlin_catalog,
    )
    help_payload = build_help_index_payload(
        interface_doc=zh_interface_doc,
        manifest_doc=manifest_doc,
        entries=entries,
        kotlin_catalog=kotlin_catalog,
        workbenches=workbenches,
        help_scenes=help_scenes,
    )
    help_json = render_help_index_json(help_payload)
    err_md_zh = render_error_codes_md(entries, version=version, kotlin_catalog=kotlin_catalog, lang="zh")
    err_md_en = render_error_codes_md(entries, version=version, kotlin_catalog=kotlin_catalog, lang="en")
    tasks_md_zh = render_tasks_reference_md(
        interface_doc=zh_interface_doc,
        interface_src_dir=interface_src_dir,
        version=version,
        lang="zh",
    )
    tasks_md_en = render_tasks_reference_md(
        interface_doc=en_interface_doc,
        interface_src_dir=interface_src_dir,
        version=version,
        lang="en",
    )

    outputs: dict[Path, str] = {
        repo_root / "app" / "src" / "main" / "res" / "values" / "strings_obs_generated.xml": xml_zh,
        repo_root / "app" / "src" / "main" / "res" / "values-en" / "strings_obs_generated.xml": xml_en,
        repo_root / "app" / "src" / "main" / "java" / "com" / "aliothmoon" / "maafw" / "diagnostics" / "ObsErrorStrings.kt": obs_kt,
        repo_root / "resource" / "resource" / "data" / "help_index.json": help_json,
        repo_root / "docs" / "zh" / "reference" / "error-codes.md": err_md_zh,
        repo_root / "docs" / "en" / "reference" / "error-codes.md": err_md_en,
        repo_root / "docs" / "zh" / "reference" / "tasks.md": tasks_md_zh,
        repo_root / "docs" / "en" / "reference" / "tasks.md": tasks_md_en,
    }

    help_raw_bytes = help_json.encode("utf-8")
    help_gzip_bytes = gzip.compress(help_raw_bytes, compresslevel=9, mtime=0)
    stats = {
        "version": version,
        "catalog_codes": len(kotlin_catalog.entries),
        "total_errors": len(entries),
        "user_hint_keys": len(hint_strings),
        "next_action_keys": len(action_strings),
        "tasks": help_payload["counts"]["tasks"],
        "options": help_payload["counts"]["options"],
        "presets": help_payload["counts"]["presets"],
        "workbenches": help_payload["counts"]["workbenches"],
        "help_scenes": help_payload["counts"]["help_scenes"],
        "help_index_raw_bytes": len(help_raw_bytes),
        "help_index_gzip_bytes": len(help_gzip_bytes),
    }
    return outputs, stats


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="确定性编译 PetitMeow 错误码 XML / ObsErrorStrings.kt / help_index.json / 参考文档"
    )
    default_root = Path(__file__).resolve().parent.parent
    parser.add_argument(
        "--repo-root",
        type=Path,
        default=default_root,
        help="仓库根目录路径（默认自动推导）",
    )
    parser.add_argument(
        "--errors-dir",
        type=Path,
        default=None,
        help="错误码 JSON 源目录（默认 <repo-root>/config/docs_src/errors）",
    )
    parser.add_argument(
        "--workbenches-dir",
        type=Path,
        default=None,
        help="工作台与离线场景 JSON 源目录（默认 <repo-root>/config/docs_src/workbenches）",
    )
    parser.add_argument(
        "--check",
        action="store_true",
        help="仅校验磁盘目标文件与编译结果零漂移，不写盘",
    )
    args = parser.parse_args(argv)
    repo_root = args.repo_root.resolve()

    try:
        outputs, stats = compile_ssot_outputs(
            repo_root,
            errors_dir=args.errors_dir,
            workbenches_dir=args.workbenches_dir,
        )
    except Exception as exc:
        print(f"[FAIL] SSOT 编译校验失败: {exc}", file=sys.stderr)
        return 1

    if args.check:
        drifts: list[str] = []
        for target_path, expected_text in outputs.items():
            rel = target_path.relative_to(repo_root).as_posix()
            if not target_path.is_file():
                drifts.append(f"缺失目标文件: {rel}")
                continue
            existing_bytes = target_path.read_bytes()
            if existing_bytes.startswith(b"\xef\xbb\xbf"):
                drifts.append(f"严禁 UTF-8 BOM: {rel}")
                continue
            normalized = existing_bytes.replace(b"\r\n", b"\n")
            expected_bytes = expected_text.encode("utf-8")
            if normalized != expected_bytes:
                drifts.append(
                    f"内容漂移: {rel} (磁盘 {len(normalized)}B vs 编译 {len(expected_bytes)}B)"
                )
        if drifts:
            for item in drifts:
                print(f"[FAIL] {item}", file=sys.stderr)
            print("请运行 python scripts/build_docs_ssot.py 重新生成全部 SSOT 产物。", file=sys.stderr)
            return 1
        print(
            f"[OK] SSOT 零漂移校验通过 ({stats['catalog_codes']} 观测码 / {stats['total_errors']} 总错误码 / "
            f"{stats['user_hint_keys']} userHintKey / {stats['next_action_keys']} nextActionKey / "
            f"{stats['tasks']} 任务 / {stats['options']} 选项 / "
            f"{stats['workbenches']} 工作台 / {stats['help_scenes']} 场景 / "
            f"help_index.json raw={stats['help_index_raw_bytes']}B gzip={stats['help_index_gzip_bytes']}B)"
        )
        return 0

    for target_path, text in outputs.items():
        target_path.parent.mkdir(parents=True, exist_ok=True)
        with target_path.open("w", encoding="utf-8", newline="\n") as fp:
            fp.write(text)

    print(
        f"[OK] 已生成 {len(outputs)} 份 SSOT 产物 ({stats['catalog_codes']} 观测码 / {stats['total_errors']} 总错误码 / "
        f"{stats['user_hint_keys']} userHintKey / {stats['next_action_keys']} nextActionKey / "
        f"{stats['tasks']} 任务 / {stats['options']} 选项 / "
        f"{stats['workbenches']} 工作台 / {stats['help_scenes']} 场景 / "
        f"help_index.json raw={stats['help_index_raw_bytes']}B gzip={stats['help_index_gzip_bytes']}B)"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
