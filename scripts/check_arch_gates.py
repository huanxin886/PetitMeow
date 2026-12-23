#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""PetitMeow 跨平台静态架构、跨端契约与隐私红线门禁脚本（Windows / Linux 通用）。

校验项：
  1. resource/manifest.json 与 resource/interface.json 版本锁严格一致且非空
  2. THIRD_PARTY_NOTICES.md 三副本 SHA-256 逐字节一致
  3. C++ OpCategory（op_category_name 实际返回值集合）与 Kotlin OP_TIMING_ALLOWED_CATEGORIES 1:1 枚举对齐
  4. 生产代码（app/src/main、core/src/main）零 Proxy.NO_PROXY 覆盖系统代理
  5. 遥测默认关闭红线（AppSettings @PrefKey 与默认值均为 "false"，且 AndroidManifest <application> 下恰有 1 条 io.sentry.auto-init="false"）
  6. build-logic 与 app/build.gradle.kts ABI 配置红线（Debug/Release 均走受校验 abiSetting，禁用破坏 BuildConfig.MAFW_PACKAGE_ABI 的 AGP splits.abi）
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import sys
import xml.etree.ElementTree as ET
from pathlib import Path

ANDROID_NS = "{http://schemas.android.com/apk/res/android}"


def _sha256(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


def _extract_braced_body(text: str, anchor_pattern: str, start_pos: int = 0) -> tuple[str | None, int]:
    m = re.search(anchor_pattern, text[start_pos:], re.S)
    if not m:
        return None, -1
    brace_start = text.find("{", start_pos + m.end() - 1)
    if brace_start < 0:
        return None, -1
    depth = 0
    for idx in range(brace_start, len(text)):
        ch = text[idx]
        if ch == "{":
            depth += 1
        elif ch == "}":
            depth -= 1
            if depth == 0:
                return text[brace_start + 1 : idx], idx + 1
    return None, -1


def _has_agp_splits_abi_block(gradle_src: str) -> bool:
    pos = 0
    while True:
        body, next_pos = _extract_braced_body(gradle_src, r"\bsplits\s*\{", start_pos=pos)
        if body is None:
            return False
        if re.search(r"\babi\s*\{", body):
            return True
        pos = next_pos


def run_arch_gates(repo_root: Path) -> tuple[bool, list[str], str]:
    errors: list[str] = []

    # 1) 版本锁：manifest.json == interface.json
    m_ver = ""
    i_ver = ""
    try:
        m_ver = str(json.loads((repo_root / "resource/manifest.json").read_text(encoding="utf-8")).get("version", "")).strip()
        i_ver = str(json.loads((repo_root / "resource/interface.json").read_text(encoding="utf-8")).get("version", "")).strip()
        if not m_ver or m_ver != i_ver:
            errors.append(f"Version mismatch: manifest={m_ver!r} vs interface={i_ver!r}")
    except Exception as exc:
        errors.append(f"Version lock check failed: {exc}")

    # 2) THIRD_PARTY_NOTICES.md 三副本逐字节一致
    notice_paths = [
        repo_root / "THIRD_PARTY_NOTICES.md",
        repo_root / "resource/THIRD_PARTY_NOTICES.md",
        repo_root / "app/src/main/assets/legal/THIRD_PARTY_NOTICES.md",
    ]
    try:
        missing = [str(p.relative_to(repo_root)) for p in notice_paths if not p.is_file()]
        if missing:
            errors.append(f"Missing THIRD_PARTY_NOTICES.md copies: {missing}")
        else:
            hashes = {str(p.relative_to(repo_root)): _sha256(p) for p in notice_paths}
            if len(set(hashes.values())) != 1:
                errors.append(f"THIRD_PARTY_NOTICES.md SHA-256 mismatch: {hashes}")
    except Exception as exc:
        errors.append(f"THIRD_PARTY_NOTICES check failed: {exc}")

    # 3) 跨端 OpCategory 1:1 对齐（直接解析函数体全部 return 字面量，不硬编码追加 "other"，且两端均须非空）
    cpp_cats: set[str] = set()
    kt_cats: set[str] = set()
    try:
        cpp_cat_src = ""
        for rel in (
            "agent/include/petit/common/runtime/op_span.hpp",
            "agent/include/petit/common/runtime/op_tracer.hpp",
        ):
            cand = repo_root / rel
            if cand.is_file():
                txt = cand.read_text(encoding="utf-8")
                if "op_category_name(" in txt:
                    cpp_cat_src = txt
                    break
        if not cpp_cat_src:
            errors.append("Cannot locate op_category_name() in C++ runtime headers")
        else:
            body, _ = _extract_braced_body(cpp_cat_src, r"op_category_name\s*\([^)]*\)[^{]*\{")
            if body is None:
                errors.append("Cannot parse op_category_name() body")
            else:
                cpp_cats = set(re.findall(r'\breturn\s+"([a-z0-9_]+)"\s*;', body))
                if not cpp_cats:
                    errors.append("Parsed 0 OpCategory literals from C++ op_category_name()")

        kt_path = repo_root / "core/src/main/kotlin/io/github/huanxin886/petitmeow/core/logging/OpTimingModels.kt"
        kt_src = kt_path.read_text(encoding="utf-8")
        m_kt = re.search(r"OP_TIMING_ALLOWED_CATEGORIES\s*:\s*Set<String>\s*=\s*setOf\((.*?)\)", kt_src, re.S)
        if not m_kt:
            errors.append("Cannot parse OP_TIMING_ALLOWED_CATEGORIES in OpTimingModels.kt")
        else:
            kt_cats = set(re.findall(r'"([a-z0-9_]+)"', m_kt.group(1)))
            if not kt_cats:
                errors.append("OP_TIMING_ALLOWED_CATEGORIES in OpTimingModels.kt must not be empty")

        if cpp_cats and kt_cats and cpp_cats != kt_cats:
            errors.append(
                f"OpCategory mismatch: cpp_only={sorted(cpp_cats - kt_cats)}, kt_only={sorted(kt_cats - cpp_cats)}"
            )
    except Exception as exc:
        errors.append(f"Cross-end OpCategory check failed: {exc}")

    # 4) 生产代码禁止 Proxy.NO_PROXY
    no_proxy_hits: list[str] = []
    for root_rel in ("app/src/main", "core/src/main"):
        root_dir = repo_root / root_rel
        if not root_dir.is_dir():
            continue
        for dp, _, fns in os.walk(root_dir):
            for fn in fns:
                if fn.endswith((".kt", ".java")):
                    p = Path(dp) / fn
                    txt = p.read_text(encoding="utf-8", errors="ignore")
                    if "Proxy.NO_PROXY" in txt:
                        no_proxy_hits.append(str(p.relative_to(repo_root)))
    if no_proxy_hits:
        errors.append(f"Forbidden Proxy.NO_PROXY found in production sources: {sorted(no_proxy_hits)}")

    # 5) 遥测默认关闭红线
    try:
        settings_kt = (repo_root / "app/src/main/java/com/aliothmoon/maafw/settings/AppSettings.kt").read_text(
            encoding="utf-8"
        )
        if not re.search(
            r'@PrefKey\(\s*default\s*=\s*"false"\s*\)\s*val\s+telemetryEnabled\s*:\s*String\s*=\s*"false"',
            settings_kt,
            re.S,
        ):
            errors.append('AppSettings.telemetryEnabled must declare @PrefKey(default = "false") and default "false"')
        if not re.search(
            r'@PrefKey\(\s*default\s*=\s*"false"\s*\)\s*val\s+telemetryAttachScreenshots\s*:\s*String\s*=\s*"false"',
            settings_kt,
            re.S,
        ):
            errors.append(
                'AppSettings.telemetryAttachScreenshots must declare @PrefKey(default = "false") and default "false"'
            )

        manifest_root = ET.parse(repo_root / "app/src/main/AndroidManifest.xml").getroot()
        app_nodes = manifest_root.findall("application")
        sentry_values: list[str] = []
        for app_node in app_nodes:
            for meta in app_node.findall("meta-data"):
                if meta.attrib.get(f"{ANDROID_NS}name") == "io.sentry.auto-init":
                    sentry_values.append(str(meta.attrib.get(f"{ANDROID_NS}value", "")))
        if len(sentry_values) != 1 or sentry_values[0] != "false":
            errors.append(
                f'AndroidManifest.xml <application> must contain exactly one io.sentry.auto-init="false", found: {sentry_values}'
            )
    except Exception as exc:
        errors.append(f"Telemetry default-off check failed: {exc}")

    # 6) build-logic 与 app/build.gradle.kts ABI 配置红线
    try:
        app_plugin_path = (
            repo_root / "build-logic/convention/src/main/kotlin/com/aliothmoon/maafw/gradle/AndroidApplicationConventionPlugin.kt"
        )
        app_plugin_src = app_plugin_path.read_text(encoding="utf-8")
        if 'listSetting("build.debugAbi"' in app_plugin_src:
            errors.append("AndroidApplicationConventionPlugin must use abiSetting() instead of listSetting() for build.debugAbi")
        if 'abiSetting("build.debugAbi"' not in app_plugin_src or 'abiSetting("build.releaseAbi"' not in app_plugin_src:
            errors.append("AndroidApplicationConventionPlugin must validate both build.debugAbi and build.releaseAbi via abiSetting()")
        if _has_agp_splits_abi_block(app_plugin_src):
            errors.append("AGP splits.abi is forbidden in AndroidApplicationConventionPlugin (breaks BuildConfig.MAFW_PACKAGE_ABI)")
        if "PETIT_AGENT_ABI_LAYOUT_REV" not in app_plugin_src:
            errors.append("AndroidApplicationConventionPlugin must expose BuildConfig.PETIT_AGENT_ABI_LAYOUT_REV from agent/CMakeLists.txt")

        cmake_path = repo_root / "agent/CMakeLists.txt"
        if cmake_path.is_file():
            abi_revs = set(re.findall(r"PETIT_ABI_LAYOUT_REV=(\d+)", cmake_path.read_text(encoding="utf-8")))
            if len(abi_revs) != 1:
                errors.append(f"agent/CMakeLists.txt must declare exactly one consistent PETIT_ABI_LAYOUT_REV, found: {sorted(abi_revs)}")

        app_gradle_path = repo_root / "app/build.gradle.kts"
        if app_gradle_path.is_file():
            app_gradle_src = app_gradle_path.read_text(encoding="utf-8")
            if _has_agp_splits_abi_block(app_gradle_src):
                errors.append("AGP splits.abi is forbidden in app/build.gradle.kts (breaks BuildConfig.MAFW_PACKAGE_ABI)")
    except Exception as exc:
        errors.append(f"build-logic ABI contract check failed: {exc}")

    summary = (
        f"ver={m_ver}, notices=3/3_eq, op_categories={len(cpp_cats)}/{len(kt_cats)}_eq, "
        f"proxy=clean, telemetry=default_off, abi_contract=strict"
    )
    return (len(errors) == 0), errors, summary


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="PetitMeow 静态架构与跨端契约门禁校验")
    parser.add_argument(
        "--repo-root",
        type=Path,
        default=Path(__file__).resolve().parent.parent,
        help="仓库根目录路径（默认自动推导）",
    )
    args = parser.parse_args(argv)
    ok, errors, summary = run_arch_gates(args.repo_root.resolve())
    if not ok:
        for err in errors:
            print(f"[FAIL] {err}", file=sys.stderr)
        return 1
    print(f"[OK] {summary}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
