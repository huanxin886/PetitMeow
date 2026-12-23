#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""PetitMeow 跨平台静态 Pipeline 图谱、模板资产与跨端自定义能力契约门禁（Windows / Linux 通用）。

校验项：
  1. 扫描 resource/resource/pipeline/*.json：合法 JSON、无 UTF-8 BOM、无跨文件重复节点名
  2. 校验所有节点的 next / on_error / (兼容) interrupt 引用（剥离 [JumpBack] / [Anchor] 前缀，
     支持字符串与 {"name": "..."} NodeAttr），目标节点 100% 存在；拦截 [JumpBack] 指向 DirectHit 节点
  3. 校验 resource/interface.json：所有 task.entry 与 task/option/case 的 pipeline_override 节点键 100% 存在，
     且覆写的 next/on_error/max_hit 均满足图谱与有界约束
  4. Tarjan 强连通分量（SCC）有向环检测：凡存在自环或大小 >= 2 的环路，环内至少 1 个节点必须声明正整数 max_hit
  5. 校验所有 template 图片路径在 resource/resource/image/ 中实际存在且无路径越界
  6. 跨端自定义能力一致校验：
     - C++ agent/src/maa_agent_actions.cpp (kActions) 与 agent/src/maa_agent_recognitions.cpp (kRecognitions)
     - Kotlin app/src/main/java/com/aliothmoon/maafw/project/HotfixModels.kt
       (DEFAULT_SUPPORTED_CUSTOM_ACTIONS / DEFAULT_SUPPORTED_CUSTOM_RECOGNITIONS)
     - 所有 Pipeline custom_action / custom_recognition 必须在对应 C++ 注册集内，且 C++ 与 Kotlin 集合 1:1 相等
"""
from __future__ import annotations

import argparse
import json
import re
import sys
from pathlib import Path
from typing import Any, NamedTuple

_PLACEHOLDER_RE = re.compile(r"^\{[A-Za-z_][A-Za-z0-9_]*\}$")
_IMAGE_FILE_EXTS = frozenset({".png", ".jpg", ".jpeg", ".bmp", ".webp"})


class EdgeRef(NamedTuple):
    target: str
    is_jump_back: bool
    is_anchor: bool


def _strip_c_style_comments(text: str) -> str:
    """移除 C++/Kotlin 的 // 与 /* ... */ 注释，同时保留字符串字面量内容不变。"""
    out: list[str] = []
    i = 0
    n = len(text)
    in_str = False
    while i < n:
        ch = text[i]
        if in_str:
            out.append(ch)
            if ch == "\\" and i + 1 < n:
                out.append(text[i + 1])
                i += 2
                continue
            if ch == '"':
                in_str = False
            i += 1
            continue
        if ch == '"':
            in_str = True
            out.append(ch)
            i += 1
            continue
        if ch == "/" and i + 1 < n and text[i + 1] == "/":
            i += 2
            while i < n and text[i] != "\n":
                i += 1
            continue
        if ch == "/" and i + 1 < n and text[i + 1] == "*":
            i += 2
            while i + 1 < n and not (text[i] == "*" and text[i + 1] == "/"):
                i += 1
            i += 2
            continue
        out.append(ch)
        i += 1
    return "".join(out)


def _extract_braced_body(text: str, anchor_pattern: str, start_pos: int = 0) -> tuple[str | None, int]:
    m = re.search(anchor_pattern, text[start_pos:], re.S)
    if not m:
        return None, -1
    brace_start = text.find("{", start_pos + m.end() - 1)
    if brace_start < 0:
        return None, -1
    depth = 0
    in_str = False
    i = brace_start
    while i < len(text):
        ch = text[i]
        if in_str:
            if ch == "\\" and i + 1 < len(text):
                i += 2
                continue
            if ch == '"':
                in_str = False
            i += 1
            continue
        if ch == '"':
            in_str = True
        elif ch == "{":
            depth += 1
        elif ch == "}":
            depth -= 1
            if depth == 0:
                return text[brace_start + 1 : i], i + 1
        i += 1
    return None, -1


def _is_positive_int(val: Any) -> bool:
    return isinstance(val, int) and not isinstance(val, bool) and val > 0


def _strip_node_prefixes(raw: str) -> EdgeRef:
    name = raw.strip()
    is_jump_back = False
    is_anchor = False
    while name.startswith("["):
        if name.startswith("[JumpBack]"):
            is_jump_back = True
            name = name[len("[JumpBack]") :]
        elif name.startswith("[Anchor]"):
            is_anchor = True
            name = name[len("[Anchor]") :]
        else:
            break
    return EdgeRef(target=name, is_jump_back=is_jump_back, is_anchor=is_anchor)


def _parse_edge_list(raw: Any, *, ctx: str, errors: list[str]) -> list[EdgeRef]:
    if raw is None:
        return []
    items = raw if isinstance(raw, list) else [raw]
    refs: list[EdgeRef] = []
    for item in items:
        if isinstance(item, str):
            ref = _strip_node_prefixes(item)
            if not ref.target:
                errors.append(f"{ctx}: empty target node reference {item!r}")
                continue
            refs.append(ref)
        elif isinstance(item, dict):
            raw_name = item.get("name")
            if not isinstance(raw_name, str) or not raw_name.strip():
                errors.append(f"{ctx}: NodeAttr missing non-empty string 'name': {item!r}")
                continue
            parsed = _strip_node_prefixes(raw_name)
            refs.append(
                EdgeRef(
                    target=parsed.target,
                    is_jump_back=parsed.is_jump_back or bool(item.get("jump_back", False)),
                    is_anchor=parsed.is_anchor or bool(item.get("anchor", False)),
                )
            )
        else:
            errors.append(f"{ctx}: unsupported edge entry type {type(item).__name__}: {item!r}")
    return refs


def _get_recognition_type(node: dict[str, Any]) -> str:
    """获取节点识别算法类型（MaaFramework 中缺省 recognition 等价于 DirectHit）。"""
    rec = node.get("recognition")
    if rec is None:
        return "DirectHit"
    if isinstance(rec, str):
        return rec
    if isinstance(rec, dict):
        rtype = rec.get("type")
        return str(rtype) if rtype else "DirectHit"
    return str(rec)


def _collect_node_templates(node: dict[str, Any]) -> list[str]:
    found: list[str] = []

    def _add(val: Any) -> None:
        if isinstance(val, str) and val.strip():
            found.append(val)
        elif isinstance(val, list):
            for x in val:
                if isinstance(x, str) and x.strip():
                    found.append(x)

    def _walk_rec_obj(obj: dict[str, Any]) -> None:
        _add(obj.get("template"))
        rec = obj.get("recognition")
        if isinstance(rec, dict):
            param = rec.get("param")
            if isinstance(param, dict):
                _walk_rec_obj(param)
        for group_key in ("all_of", "any_of"):
            sub = obj.get(group_key)
            if isinstance(sub, list):
                for entry in sub:
                    if isinstance(entry, dict):
                        _walk_rec_obj(entry)

    _walk_rec_obj(node)
    return found


def _collect_node_custom_capabilities(node: dict[str, Any]) -> tuple[list[str], list[str]]:
    """返回节点引用的 (custom_actions, custom_recognitions)。"""
    actions: list[str] = []
    recos: list[str] = []

    ca = node.get("custom_action")
    if isinstance(ca, str) and ca.strip():
        actions.append(ca.strip())
    act = node.get("action")
    if isinstance(act, dict):
        ap = act.get("param")
        if isinstance(ap, dict):
            ca2 = ap.get("custom_action")
            if isinstance(ca2, str) and ca2.strip():
                actions.append(ca2.strip())

    def _walk_rec(obj: dict[str, Any]) -> None:
        cr = obj.get("custom_recognition")
        if isinstance(cr, str) and cr.strip():
            recos.append(cr.strip())
        rec = obj.get("recognition")
        if isinstance(rec, dict):
            rp = rec.get("param")
            if isinstance(rp, dict):
                _walk_rec(rp)
        for group_key in ("all_of", "any_of"):
            sub = obj.get(group_key)
            if isinstance(sub, list):
                for entry in sub:
                    if isinstance(entry, dict):
                        _walk_rec(entry)

    _walk_rec(node)
    return actions, recos


def _collect_declared_anchors(nodes: dict[str, dict[str, Any]]) -> set[str]:
    anchors: set[str] = set()
    for node in nodes.values():
        anc = node.get("anchor")
        if isinstance(anc, str) and anc.strip():
            anchors.add(anc.strip())
        elif isinstance(anc, list):
            for x in anc:
                if isinstance(x, str) and x.strip():
                    anchors.add(x.strip())
        elif isinstance(anc, dict):
            for k in anc.keys():
                if isinstance(k, str) and k.strip():
                    anchors.add(k.strip())
    return anchors


def _tarjan_sccs(nodes: list[str], adj: dict[str, set[str]]) -> list[list[str]]:
    """迭代版 Tarjan 强连通分量算法，避免深图触发 Python 递归栈限制。"""
    index_counter = 0
    indices: dict[str, int] = {}
    lowlink: dict[str, int] = {}
    on_stack: set[str] = set()
    stack: list[str] = []
    sccs: list[list[str]] = []

    for start in nodes:
        if start in indices:
            continue
        call_stack: list[tuple[str, list[str], int]] = [(start, sorted(adj.get(start, set())), 0)]
        indices[start] = lowlink[start] = index_counter
        index_counter += 1
        stack.append(start)
        on_stack.add(start)

        while call_stack:
            v, neighbors, idx = call_stack[-1]
            if idx < len(neighbors):
                call_stack[-1] = (v, neighbors, idx + 1)
                w = neighbors[idx]
                if w not in indices:
                    indices[w] = lowlink[w] = index_counter
                    index_counter += 1
                    stack.append(w)
                    on_stack.add(w)
                    call_stack.append((w, sorted(adj.get(w, set())), 0))
                elif w in on_stack:
                    if indices[w] < lowlink[v]:
                        lowlink[v] = indices[w]
            else:
                call_stack.pop()
                if call_stack:
                    parent = call_stack[-1][0]
                    if lowlink[v] < lowlink[parent]:
                        lowlink[parent] = lowlink[v]
                if lowlink[v] == indices[v]:
                    comp: list[str] = []
                    while True:
                        w = stack.pop()
                        on_stack.remove(w)
                        comp.append(w)
                        if w == v:
                            break
                    sccs.append(comp)
    return sccs


def _parse_cpp_registry(path: Path, symbol: str, errors: list[str]) -> set[str] | None:
    if not path.is_file():
        errors.append(f"Missing C++ registry source: {path.as_posix()}")
        return None
    raw = path.read_bytes()
    if raw.startswith(b"\xef\xbb\xbf"):
        errors.append(f"UTF-8 BOM detected in C++ registry source: {path.as_posix()}")
    cleaned = _strip_c_style_comments(raw.decode("utf-8"))
    body, _ = _extract_braced_body(cleaned, rf"\b{re.escape(symbol)}\b[^=;]*=\s*\{{")
    if body is None:
        errors.append(f"Cannot locate {symbol} table in {path.as_posix()}")
        return None
    return set(re.findall(r'\{\s*"([^"]+)"\s*,', body))


def _parse_kotlin_capability_set(src: str, prop_name: str, path: Path, errors: list[str]) -> set[str] | None:
    pattern = rf"\b{re.escape(prop_name)}\b(?:\s*:\s*Set<String>)?\s*=\s*(emptySet\s*\(\s*\)|setOf\s*\((.*?)\))"
    m = re.search(pattern, src, re.S)
    if not m:
        errors.append(f"Cannot parse {prop_name} in {path.as_posix()}")
        return None
    if m.group(1).startswith("emptySet"):
        return set()
    return set(re.findall(r'"([^"]+)"', m.group(2) or ""))


def _validate_template_path(image_root: Path, tpl: str, ctx: str, errors: list[str]) -> None:
    rel = tpl.replace("\\", "/").lstrip("/")
    if not rel or ".." in Path(rel).parts:
        errors.append(f"{ctx}: invalid template path {tpl!r}")
        return
    resolved_root = image_root.resolve()
    cand = (image_root / rel).resolve()
    try:
        cand.relative_to(resolved_root)
    except ValueError:
        errors.append(f"{ctx}: template path escapes image root: {tpl!r}")
        return
    if cand.suffix.lower() in _IMAGE_FILE_EXTS:
        if not cand.is_file():
            errors.append(f"{ctx}: missing template image '{tpl}' (expected {cand.as_posix()})")
    else:
        if not (cand.is_file() or (cand.is_dir() and any(cand.rglob("*.png")))):
            errors.append(f"{ctx}: missing template path '{tpl}'")


def run_pipeline_graph_check(repo_root: Path) -> tuple[bool, list[str], str]:
    errors: list[str] = []
    pipeline_dir = repo_root / "resource" / "resource" / "pipeline"
    image_root = repo_root / "resource" / "resource" / "image"
    interface_path = repo_root / "resource" / "interface.json"

    # 1) 扫描全部 Pipeline JSON：无 BOM、合法 JSON、无跨文件重复节点名
    nodes: dict[str, dict[str, Any]] = {}
    node_origin: dict[str, str] = {}
    pipeline_files: list[Path] = []
    if not pipeline_dir.is_dir():
        errors.append(f"Missing pipeline directory: {pipeline_dir.as_posix()}")
    else:
        pipeline_files = sorted(
            p for p in pipeline_dir.rglob("*.json")
            if not any(part.startswith(".") for part in p.relative_to(pipeline_dir).parts)
        )
        if not pipeline_files:
            errors.append(f"No pipeline JSON files found under {pipeline_dir.as_posix()}")
        for p in pipeline_files:
            rel_name = p.relative_to(repo_root).as_posix()
            raw = p.read_bytes()
            if raw.startswith(b"\xef\xbb\xbf"):
                errors.append(f"UTF-8 BOM detected in pipeline file: {rel_name}")
                continue
            try:
                doc = json.loads(raw.decode("utf-8"))
            except Exception as exc:
                errors.append(f"Invalid JSON in pipeline file {rel_name}: {exc}")
                continue
            if not isinstance(doc, dict):
                errors.append(f"Pipeline file {rel_name} root must be a JSON object")
                continue
            for node_name, node_body in doc.items():
                if node_name.startswith("$"):
                    continue
                if not isinstance(node_body, dict):
                    errors.append(f"Node '{node_name}' in {rel_name} must be a JSON object")
                    continue
                if node_name in nodes:
                    errors.append(
                        f"Duplicate node '{node_name}' across {node_origin[node_name]} and {rel_name}"
                    )
                    continue
                nodes[node_name] = node_body
                node_origin[node_name] = rel_name

    declared_anchors = _collect_declared_anchors(nodes)
    adj: dict[str, set[str]] = {name: set() for name in nodes}
    used_actions: dict[str, list[str]] = {}
    used_recos: dict[str, list[str]] = {}
    template_count = 0

    # 2) 节点引用、JumpBack DirectHit 禁令、模板与自定义算子收集
    for node_name, node_body in nodes.items():
        origin = node_origin[node_name]
        for field in ("next", "on_error", "interrupt"):
            if field not in node_body:
                continue
            refs = _parse_edge_list(node_body[field], ctx=f"{origin}::{node_name}.{field}", errors=errors)
            for ref in refs:
                if ref.is_anchor:
                    if ref.target not in declared_anchors:
                        errors.append(
                            f"{origin}::{node_name}.{field} references undeclared anchor '[Anchor]{ref.target}'"
                        )
                    continue
                if ref.target not in nodes:
                    errors.append(
                        f"{origin}::{node_name}.{field} dangling reference to missing node '{ref.target}'"
                    )
                    continue
                if ref.is_jump_back:
                    # [JumpBack] 执行完毕后会回跳至父节点：禁止指向 DirectHit 防无限抢占，且至少一方必须声明正整数 max_hit。
                    target_reco = _get_recognition_type(nodes[ref.target])
                    if target_reco == "DirectHit":
                        errors.append(
                            f"{origin}::{node_name}.{field} uses [JumpBack] to DirectHit node '{ref.target}' "
                            "(forbidden: causes infinite preemption loop)"
                        )
                    # [JumpBack] 执行完毕后会回跳至父节点继续评估 next，父节点本身不会重新计次；
                    # 因此必须强制要求目标节点自身声明正整数 max_hit，杜绝无限抢占环。
                    if not _is_positive_int(nodes[ref.target].get("max_hit")):
                        errors.append(
                            f"{origin}::{node_name}.{field} uses [JumpBack] to '{ref.target}' "
                            "without positive max_hit on target node"
                        )
                else:
                    adj[node_name].add(ref.target)

        # And / Or 节点名引用校验
        for group_key in ("all_of", "any_of"):
            entries = node_body.get(group_key)
            if isinstance(entries, list):
                for entry in entries:
                    if isinstance(entry, str) and entry not in nodes:
                        errors.append(
                            f"{origin}::{node_name}.{group_key} dangling reference to missing node '{entry}'"
                        )

        # max_hit 字段合法性校验（若显式声明，必须为正整数）
        if "max_hit" in node_body and not _is_positive_int(node_body["max_hit"]):
            errors.append(
                f"{origin}::{node_name}.max_hit must be a positive integer, got {node_body['max_hit']!r}"
            )

        # 模板路径存在性校验
        for tpl in _collect_node_templates(node_body):
            template_count += 1
            _validate_template_path(image_root, tpl, f"{origin}::{node_name}", errors)

        # 收集自定义算子引用
        c_acts, c_recs = _collect_node_custom_capabilities(node_body)
        for ca in c_acts:
            used_actions.setdefault(ca, []).append(f"{origin}::{node_name}")
        for cr in c_recs:
            used_recos.setdefault(cr, []).append(f"{origin}::{node_name}")

    # 3) 校验 resource/interface.json 中的 entry 与所有 pipeline_override 节点键、覆写引用及 max_hit
    interface_override_nodes = 0
    if not interface_path.is_file():
        errors.append(f"Missing interface.json: {interface_path.as_posix()}")
    else:
        raw_if = interface_path.read_bytes()
        if raw_if.startswith(b"\xef\xbb\xbf"):
            errors.append("UTF-8 BOM detected in resource/interface.json")
        else:
            try:
                iface = json.loads(raw_if.decode("utf-8"))
            except Exception as exc:
                errors.append(f"Invalid JSON in resource/interface.json: {exc}")
                iface = None

            if isinstance(iface, dict):
                def _check_override_block(po: Any, ctx: str) -> None:
                    nonlocal interface_override_nodes
                    if po is None:
                        return
                    if not isinstance(po, dict):
                        errors.append(f"{ctx}: pipeline_override must be a JSON object")
                        return
                    for target_node, patch in po.items():
                        interface_override_nodes += 1
                        if target_node not in nodes:
                            errors.append(
                                f"{ctx}: pipeline_override references missing pipeline node '{target_node}'"
                            )
                            continue
                        if not isinstance(patch, dict):
                            errors.append(f"{ctx}: pipeline_override[{target_node!r}] must be a JSON object")
                            continue
                        if "max_hit" in patch:
                            mh = patch["max_hit"]
                            if _is_positive_int(mh):
                                pass
                            elif isinstance(mh, str) and _PLACEHOLDER_RE.fullmatch(mh):
                                if not _is_positive_int(nodes[target_node].get("max_hit")):
                                    errors.append(
                                        f"{ctx}: node '{target_node}' overrides max_hit with placeholder {mh!r} "
                                        "but base pipeline node lacks a positive integer max_hit"
                                    )
                            else:
                                errors.append(
                                    f"{ctx}: node '{target_node}' has invalid max_hit override {mh!r}"
                                )
                        for field in ("next", "on_error", "interrupt"):
                            if field not in patch:
                                continue
                            refs = _parse_edge_list(patch[field], ctx=f"{ctx}::{target_node}.{field}", errors=errors)
                            for ref in refs:
                                if ref.is_anchor:
                                    if ref.target not in declared_anchors:
                                        errors.append(
                                            f"{ctx}::{target_node}.{field} references undeclared anchor '[Anchor]{ref.target}'"
                                        )
                                    continue
                                if ref.target not in nodes:
                                    errors.append(
                                        f"{ctx}::{target_node}.{field} dangling reference to missing node '{ref.target}'"
                                    )
                                    continue
                                if ref.is_jump_back:
                                    eff_target = dict(nodes[ref.target])
                                    if isinstance(po.get(ref.target), dict):
                                        eff_target.update(po[ref.target])
                                    if _get_recognition_type(eff_target) == "DirectHit":
                                        errors.append(
                                            f"{ctx}::{target_node}.{field} uses [JumpBack] to DirectHit node '{ref.target}'"
                                        )
                                    if not _is_positive_int(eff_target.get("max_hit")):
                                        errors.append(
                                            f"{ctx}::{target_node}.{field} uses [JumpBack] to '{ref.target}' "
                                            "without positive max_hit on target node"
                                        )
                                else:
                                    adj[target_node].add(ref.target)
                        for tpl in _collect_node_templates(patch):
                            _validate_template_path(image_root, tpl, f"{ctx}::{target_node}", errors)
                        c_acts, c_recs = _collect_node_custom_capabilities(patch)
                        for ca in c_acts:
                            used_actions.setdefault(ca, []).append(f"{ctx}::{target_node}")
                        for cr in c_recs:
                            used_recos.setdefault(cr, []).append(f"{ctx}::{target_node}")

                for task in iface.get("task", []):
                    if not isinstance(task, dict):
                        continue
                    tname = task.get("name", "<unnamed>")
                    entry = task.get("entry")
                    if not isinstance(entry, str) or entry not in nodes:
                        errors.append(f"interface.json task '{tname}' entry '{entry}' not found in pipeline nodes")
                    _check_override_block(task.get("pipeline_override"), f"interface.task[{tname}]")

                options = iface.get("option", {})
                if isinstance(options, dict):
                    for opt_name, opt_def in options.items():
                        if not isinstance(opt_def, dict):
                            continue
                        _check_override_block(opt_def.get("pipeline_override"), f"interface.option[{opt_name}]")
                        for case in opt_def.get("cases", []):
                            if not isinstance(case, dict):
                                continue
                            cname = case.get("name", "<unnamed>")
                            _check_override_block(
                                case.get("pipeline_override"),
                                f"interface.option[{opt_name}].case[{cname}]",
                            )

    # 4) Tarjan SCC 有向环检测：
    #    先统计主流程图的全部强连通环数；再剥离所有带正整数 max_hit 的有界节点后对剩余子图做 Tarjan SCC，
    #    确保任意嵌套/独立子环均至少包含 1 个正整数 max_hit 节点（彻底杜绝无界死循环）。
    all_sccs = _tarjan_sccs(sorted(nodes.keys()), adj)
    cycle_sccs = [
        comp for comp in all_sccs if len(comp) >= 2 or (len(comp) == 1 and comp[0] in adj.get(comp[0], set()))
    ]
    unbounded_nodes = sorted(n for n, body in nodes.items() if not _is_positive_int(body.get("max_hit")))
    unbounded_set = set(unbounded_nodes)
    unbounded_adj = {n: adj.get(n, set()) & unbounded_set for n in unbounded_nodes}
    for comp in _tarjan_sccs(unbounded_nodes, unbounded_adj):
        if len(comp) >= 2 or (len(comp) == 1 and comp[0] in unbounded_adj.get(comp[0], set())):
            errors.append(
                f"Unbounded cycle detected without positive max_hit on any node in SCC: {sorted(comp)}"
            )
    bounded_cycles = len(cycle_sccs)

    # 5) 跨端自定义能力一致校验：Pipeline ⊂ C++ 且 C++ == Kotlin
    cpp_actions_path = repo_root / "agent" / "src" / "maa_agent_actions.cpp"
    cpp_recos_path = repo_root / "agent" / "src" / "maa_agent_recognitions.cpp"
    kt_hotfix_path = repo_root / "app" / "src" / "main" / "java" / "com" / "aliothmoon" / "maafw" / "project" / "HotfixModels.kt"

    cpp_actions = _parse_cpp_registry(cpp_actions_path, "kActions", errors)
    cpp_recos = _parse_cpp_registry(cpp_recos_path, "kRecognitions", errors)
    if cpp_actions is not None and not cpp_actions:
        errors.append(f"Parsed 0 actions from {cpp_actions_path.as_posix()} kActions")

    kt_actions: set[str] | None = None
    kt_recos: set[str] | None = None
    if not kt_hotfix_path.is_file():
        errors.append(f"Missing Kotlin capability whitelist: {kt_hotfix_path.as_posix()}")
    else:
        raw_kt = kt_hotfix_path.read_bytes()
        if raw_kt.startswith(b"\xef\xbb\xbf"):
            errors.append(f"UTF-8 BOM detected in {kt_hotfix_path.as_posix()}")
        cleaned_kt = _strip_c_style_comments(raw_kt.decode("utf-8"))
        kt_actions = _parse_kotlin_capability_set(cleaned_kt, "DEFAULT_SUPPORTED_CUSTOM_ACTIONS", kt_hotfix_path, errors)
        kt_recos = _parse_kotlin_capability_set(
            cleaned_kt, "DEFAULT_SUPPORTED_CUSTOM_RECOGNITIONS", kt_hotfix_path, errors
        )

    if cpp_actions is not None:
        unknown_acts = sorted(set(used_actions.keys()) - cpp_actions)
        if unknown_acts:
            detail = {a: used_actions[a][:3] for a in unknown_acts}
            errors.append(f"Pipeline references unregistered custom_action(s): {detail}")
    if cpp_recos is not None:
        unknown_recs = sorted(set(used_recos.keys()) - cpp_recos)
        if unknown_recs:
            detail = {r: used_recos[r][:3] for r in unknown_recs}
            errors.append(f"Pipeline references unregistered custom_recognition(s): {detail}")

    if cpp_actions is not None and kt_actions is not None and cpp_actions != kt_actions:
        errors.append(
            f"CustomAction registry mismatch (C++ vs Kotlin): "
            f"cpp_only={sorted(cpp_actions - kt_actions)}, kt_only={sorted(kt_actions - cpp_actions)}"
        )
    if cpp_recos is not None and kt_recos is not None and cpp_recos != kt_recos:
        errors.append(
            f"CustomRecognition registry mismatch (C++ vs Kotlin): "
            f"cpp_only={sorted(cpp_recos - kt_recos)}, kt_only={sorted(kt_recos - cpp_recos)}"
        )

    summary = (
        f"pipelines={len(pipeline_files)}, nodes={len(nodes)}, cycles={bounded_cycles}_bounded, "
        f"templates={template_count}, overrides={interface_override_nodes}, "
        f"actions={len(cpp_actions) if cpp_actions is not None else 'ERR'}/"
        f"{len(kt_actions) if kt_actions is not None else 'ERR'}, "
        f"recos={len(cpp_recos) if cpp_recos is not None else 'ERR'}/"
        f"{len(kt_recos) if kt_recos is not None else 'ERR'}"
    )
    return (len(errors) == 0), errors, summary


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="PetitMeow 静态 Pipeline 图谱与跨端自定义能力契约校验")
    parser.add_argument(
        "--repo-root",
        type=Path,
        default=Path(__file__).resolve().parent.parent,
        help="仓库根目录路径（默认自动推导）",
    )
    args = parser.parse_args(argv)
    ok, errors, summary = run_pipeline_graph_check(args.repo_root.resolve())
    if not ok:
        print(f"[FAIL] Pipeline 图谱与跨端契约校验失败（{len(errors)} 项错误）：", file=sys.stderr)
        for err in errors:
            print(f"  - {err}", file=sys.stderr)
        return 1
    print(f"[OK] {summary}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
