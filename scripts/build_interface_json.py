#!/usr/bin/env python3
"""模块化编译 `config/interface_src/` 为标准 MAA Project Interface V2 `resource/interface.json`。

支持：
1. 默认模式：确定性生成 `resource/interface.json`（UTF-8 无 BOM、2 空格缩进、尾部纯 LF）；
   当 `config/docs_src/i18n/en_overlay.json` 存在时自动启用 PI V2 原生 `$key` 多语模式，
   同步确定性生成 `resource/locales/zh-cn.json` 与 `resource/locales/en.json`；
   当 `config/docs_src/i18n/case_descriptions.json` 存在时自动注入 `cases[].description`。
2. `--check` 模式：在内存中编译并与磁盘目标文件（含 `locales/*.json`）逐字节比对，发生漂移时返回退出码 1。
"""

from __future__ import annotations

import argparse
import copy
import json
import re
import sys
from pathlib import Path
from typing import Any

VALID_MATURITIES = frozenset({"stable", "new", "experimental"})
_VAR_PATTERN = re.compile(r"\$\{([A-Za-z_][A-Za-z0-9_]*)\}")
_URL_PATTERN = re.compile(r"https?://", re.IGNORECASE)
_CJK_PATTERN = re.compile(r"[\u3400-\u4dbf\u4e00-\u9fff\uf900-\ufaff]")
_EXPLICIT_PATH_PREFIXES = ("./", "../", ".\\", "..\\")

# 顶层与固定结构字段的内建英文回退表（仅在 en_overlay.json 未显式覆盖对应项时生效）
_BUILTIN_EN_META: dict[str, str] = {
    "description": (
        "Offline Android automation resource pack for Petit Planet covering 63 tasks across 8 groups: "
        "game lifecycle, daily claims, auto fishing, gathering and beachcombing, crafting and rhythm, "
        "map utilities, exploration assist, and developer tools."
    ),
    "contact": "Report issues and feedback on the huanxin886/PetitMeow GitHub Issues page.",
}

_BUILTIN_EN_CONTROLLERS: dict[str, dict[str, str]] = {
    "petit_android": {
        "label": "Android (Auto-mapped Backend)",
        "description": (
            "Automatically maps to Shizuku, Root, or Accessibility foreground controller "
            "with a 720px short-side baseline."
        ),
    },
}

_BUILTIN_EN_RESOURCES: dict[str, dict[str, str]] = {
    "default": {
        "label": "Default Resources (720P Baseline)",
        "description": (
            "Includes 50 720P touch templates, default 1280x720 safe-area anchors (18 points and 33 ROIs), "
            "built-in redeem codes, PP-OCRv6 small OCR models, and fish detection ONNX v8."
        ),
    },
    "hd_1080p": {
        "label": "HD Resources (1080P Baseline)",
        "description": (
            "Optimized for 1920x1080 virtual displays and high-resolution screens: overlays 50 1080P touch "
            "templates with native 1920x1080 anchors for 1:1 matching and links the 1080P virtual display preset."
        ),
    },
}

_BUILTIN_EN_INPUT_DESCRIPTIONS: dict[str, str] = {
    "可通过 adb shell pm list packages 或系统应用信息页查询。": (
        "Check via adb shell pm list packages or the system App Info screen."
    ),
    "支持合法 Android 包名或包名与主 Activity 全名。": (
        "Accepts a valid Android package name or full package and main Activity name."
    ),
}

_BUILTIN_EN_PATTERN_MSGS: dict[str, str] = {
    "请填写 1–8 组有效 HSV 范围（允许空格与 H 红区回绕），例如 166-12, 85-190, 64-235。": (
        "Enter 1-8 valid HSV ranges (spaces and red hue wrap-around allowed), e.g. 166-12, 85-190, 64-235."
    ),
    "请填写合法的 Android 包名（例如 com.miHoYo.Planet 或 com.miHoYo.Planet.bilibili）": (
        "Enter a valid Android package name (e.g. com.miHoYo.Planet or com.miHoYo.Planet.bilibili)"
    ),
    "请填写合法的 Android 包名（例如 com.miHoYo.Planet）": (
        "Enter a valid Android package name (e.g. com.miHoYo.Planet)"
    ),
    "请填写合法的 Android 包名（例如 com.miHoYo.Planet），或取消勾选本任务": (
        "Enter a valid Android package name (e.g. com.miHoYo.Planet), or uncheck this task"
    ),
    "请留空或输入 1 到 64 位英文字母、数字、下划线或短横线": (
        "Leave blank or enter 1-64 letters, digits, underscores, or hyphens"
    ),
    "请留空或输入 8 位字母与数字组合（至少包含 1 位字母）": (
        "Leave blank or enter an 8-character alphanumeric code with at least 1 letter"
    ),
    "请输入 0 到 10000 之间的整数（0 表示不限次数）": (
        "Enter an integer between 0 and 10000 (0 for unlimited)"
    ),
    "请输入 1 到 15 之间的数字（最多 2 位小数）": (
        "Enter a number between 1 and 15 (up to 2 decimal places)"
    ),
    "请输入 1 到 32 位中英文、数字、下划线或短横线": (
        "Enter 1-32 letters, CJK characters, digits, underscores, or hyphens"
    ),
    "请输入 1 到 32 位英文字母、数字、下划线或短横线": (
        "Enter 1-32 letters, digits, underscores, or hyphens"
    ),
    "请输入 UTC+8 24 小时时段，例如 07:00-16:00": (
        "Enter a UTC+8 24-hour time window, e.g. 07:00-16:00"
    ),
    "请输入有效的 24 小时制时间，例如 05:50 或 23:30": (
        "Enter a valid 24-hour time, e.g. 05:50 or 23:30"
    ),
}

_RE_INT_RANGE = re.compile(r"^请输入 (-?\d+) 到 (-?\d+) 之间的整数$")
_RE_POS_INT_RANGE = re.compile(r"^请输入 (-?\d+) 到 (-?\d+) 之间的正整数$")
_RE_SEC_RANGE = re.compile(r"^请输入 (-?\d+) 到 (-?\d+) 之间的整数秒数$")
_RE_TIME_24H = re.compile(r"^请输入 24 小时时间，例如 (\d{2}:\d{2})$")


def _load_json(path: Path) -> Any:
    raw = path.read_bytes()
    if raw.startswith(b"\xef\xbb\xbf"):
        raise ValueError(f"禁止 UTF-8 BOM: {path}")
    return json.loads(raw.decode("utf-8"))


def _assert_no_urls(obj: Any, path: str) -> None:
    if isinstance(obj, dict):
        for k, v in obj.items():
            child = f"{path}.{k}" if path else str(k)
            if isinstance(k, str) and _URL_PATTERN.search(k):
                raise ValueError(f"禁止在键名中包含 http(s):// URL: {child}")
            _assert_no_urls(v, child)
    elif isinstance(obj, list):
        for idx, item in enumerate(obj):
            _assert_no_urls(item, f"{path}[{idx}]")
    elif isinstance(obj, str):
        if _URL_PATTERN.search(obj):
            raise ValueError(f"禁止包含 http(s):// URL: {path}")


def _translate_builtin_pattern_msg(zh_text: str) -> str | None:
    if zh_text in _BUILTIN_EN_PATTERN_MSGS:
        return _BUILTIN_EN_PATTERN_MSGS[zh_text]
    m = _RE_INT_RANGE.fullmatch(zh_text)
    if m:
        return f"Enter an integer between {m.group(1)} and {m.group(2)}"
    m = _RE_POS_INT_RANGE.fullmatch(zh_text)
    if m:
        return f"Enter a positive integer between {m.group(1)} and {m.group(2)}"
    m = _RE_SEC_RANGE.fullmatch(zh_text)
    if m:
        return f"Enter an integer between {m.group(1)} and {m.group(2)} seconds"
    m = _RE_TIME_24H.fullmatch(zh_text)
    if m:
        return f"Enter a 24-hour time, e.g. {m.group(1)}"
    return None


def _substitute_vars(obj: Any, vars_map: dict[str, Any], *, context: str) -> Any:
    """递归展开字符串与字典键中的 `${var}` 占位符，不触碰 MAA 运行时 `{param}` 语法。"""
    if isinstance(obj, str):
        exact = _VAR_PATTERN.fullmatch(obj)
        if exact is not None:
            key = exact.group(1)
            if key not in vars_map:
                raise ValueError(f"{context}: 未定义的模板变量 ${{{key}}}")
            return copy.deepcopy(vars_map[key])

        def _replace(match: re.Match[str]) -> str:
            key = match.group(1)
            if key not in vars_map:
                raise ValueError(f"{context}: 未定义的模板变量 ${{{key}}}")
            return str(vars_map[key])

        return _VAR_PATTERN.sub(_replace, obj)

    if isinstance(obj, list):
        return [_substitute_vars(item, vars_map, context=context) for item in obj]

    if isinstance(obj, dict):
        result: dict[str, Any] = {}
        for k, v in obj.items():
            new_k = _substitute_vars(k, vars_map, context=context) if isinstance(k, str) else k
            result[new_k] = _substitute_vars(v, vars_map, context=context)
        return result

    return obj


def _merge_override(base: dict[str, Any], override: dict[str, Any]) -> dict[str, Any]:
    """合并模板实例覆写项：标量与列表直接覆盖，字典按键浅层/递归合并。"""
    merged = copy.deepcopy(base)
    for k, v in override.items():
        if isinstance(v, dict) and isinstance(merged.get(k), dict):
            merged[k] = _merge_override(merged[k], v)
        else:
            merged[k] = copy.deepcopy(v)
    return merged


def _resolve_target_nodes(spec: dict[str, Any], *, opt_name: str) -> list[str]:
    if "nodes" in spec:
        nodes = spec["nodes"]
        if not isinstance(nodes, list) or not nodes:
            raise ValueError(f"选项 {opt_name}: nodes 必须为非空字符串列表")
        return [str(n) for n in nodes]
    if "node" in spec:
        return [str(spec["node"])]
    return []


def _expand_switch(spec: dict[str, Any], *, opt_name: str) -> dict[str, Any]:
    names = spec.get("names", ["on", "off"])
    labels = spec.get("labels", ["开启（推荐）", "关闭"])
    values = spec.get("values", [True, False])
    if len(names) != 2 or len(labels) != 2:
        raise ValueError(f"选项 {opt_name}: switch 必须恰好包含 2 个分支")

    default_case = spec.get("default", spec.get("default_case", names[0]))
    case_options: dict[str, list[str]] = spec.get("case_options", {})
    case_overrides = spec.get("case_overrides")
    case_params = spec.get("case_params")
    nodes = _resolve_target_nodes(spec, opt_name=opt_name)
    param = spec.get("param")

    cases: list[dict[str, Any]] = []
    for idx in range(2):
        cname = names[idx]
        case_obj: dict[str, Any] = {
            "name": cname,
            "label": labels[idx],
        }
        if cname in case_options:
            case_obj["option"] = list(case_options[cname])

        if case_overrides is not None:
            case_obj["pipeline_override"] = copy.deepcopy(case_overrides[idx])
        elif case_params is not None:
            if not nodes:
                raise ValueError(f"选项 {opt_name}: 使用 case_params 时必须指定 node/nodes")
            case_obj["pipeline_override"] = {
                n: {"custom_action_param": copy.deepcopy(case_params[idx])} for n in nodes
            }
        else:
            if not nodes or not param:
                raise ValueError(f"选项 {opt_name}: switch 必须提供 node 与 param")
            case_obj["pipeline_override"] = {
                n: {"custom_action_param": {param: values[idx]}} for n in nodes
            }
        cases.append(case_obj)

    out: dict[str, Any] = {
        "type": "switch",
        "label": spec["label"],
    }
    if "description" in spec:
        out["description"] = spec["description"]
    out["default_case"] = default_case
    out["cases"] = cases
    return out


def _expand_input(spec: dict[str, Any], *, opt_name: str) -> dict[str, Any]:
    if "inputs" in spec:
        inputs_list = copy.deepcopy(spec["inputs"])
    else:
        param = spec.get("param")
        input_name = spec.get("input_name", param)
        if not input_name:
            raise ValueError(f"选项 {opt_name}: input 必须提供 input_name 或 param")
        inp: dict[str, Any] = {
            "name": input_name,
            "label": spec["input_label"],
        }
        if "input_description" in spec:
            inp["description"] = spec["input_description"]
        inp["pipeline_type"] = spec.get("pipeline_type", "int")
        if "default" in spec:
            inp["default"] = spec["default"]
        if "verify" in spec:
            inp["verify"] = spec["verify"]
        if "pattern_msg" in spec:
            inp["pattern_msg"] = spec["pattern_msg"]
        if "password" in spec:
            inp["password"] = spec["password"]
        inputs_list = [inp]

    if "pipeline_override" in spec:
        pipeline_override = copy.deepcopy(spec["pipeline_override"])
    else:
        nodes = _resolve_target_nodes(spec, opt_name=opt_name)
        if not nodes:
            raise ValueError(f"选项 {opt_name}: input 缺少 node/nodes 或 pipeline_override")
        if "params" in spec:
            raw_params = spec["params"]
            if isinstance(raw_params, dict):
                cap = copy.deepcopy(raw_params)
            else:
                cap = {p: f"{{{p}}}" for p in raw_params}
        elif "inputs" in spec:
            cap = {item["name"]: f"{{{item['name']}}}" for item in inputs_list}
        else:
            param = spec.get("param", inputs_list[0]["name"])
            cap = {param: f"{{{inputs_list[0]['name']}}}"}
        pipeline_override = {n: {"custom_action_param": copy.deepcopy(cap)} for n in nodes}

    out: dict[str, Any] = {
        "type": "input",
        "label": spec["label"],
    }
    if "description" in spec:
        out["description"] = spec["description"]
    out["inputs"] = inputs_list
    out["pipeline_override"] = pipeline_override
    return out


def _expand_select(spec: dict[str, Any], *, opt_name: str) -> dict[str, Any]:
    nodes = _resolve_target_nodes(spec, opt_name=opt_name)
    param = spec.get("param")
    cases: list[dict[str, Any]] = []

    for raw_case in spec["cases"]:
        case_obj: dict[str, Any] = {
            "name": raw_case["name"],
            "label": raw_case["label"],
        }
        if "description" in raw_case:
            case_obj["description"] = raw_case["description"]
        if "option" in raw_case:
            case_obj["option"] = list(raw_case["option"])

        if "pipeline_override" in raw_case:
            case_obj["pipeline_override"] = copy.deepcopy(raw_case["pipeline_override"])
        elif "params" in raw_case:
            if not nodes:
                raise ValueError(f"选项 {opt_name}: 分支 {raw_case['name']} 使用 params 时必须指定 node/nodes")
            case_obj["pipeline_override"] = {
                n: {"custom_action_param": copy.deepcopy(raw_case["params"])} for n in nodes
            }
        else:
            if not nodes or not param:
                raise ValueError(
                    f"选项 {opt_name}: 分支 {raw_case['name']} 缺少 pipeline_override 且未指定 node+param"
                )
            val = raw_case.get("value", raw_case["name"])
            case_obj["pipeline_override"] = {
                n: {"custom_action_param": {param: copy.deepcopy(val)}} for n in nodes
            }
        cases.append(case_obj)

    out: dict[str, Any] = {
        "type": "select",
        "label": spec["label"],
    }
    if "description" in spec:
        out["description"] = spec["description"]
    out["default_case"] = spec["default_case"]
    out["cases"] = cases
    return out


def _resolve_option_spec(
    raw_spec: dict[str, Any],
    templates: dict[str, dict[str, Any]],
    *,
    opt_name: str,
    depth: int = 0,
) -> dict[str, Any]:
    """展开 `$use` 模板继承与 `$kind` 语法糖为标准 PI V2 选项定义。"""
    if depth > 8:
        raise ValueError(f"选项 {opt_name}: 模板嵌套层数过深，疑似循环引用")

    spec = copy.deepcopy(raw_spec)
    if "$use" in spec:
        tpl_name = spec.pop("$use")
        if tpl_name not in templates:
            raise ValueError(f"选项 {opt_name}: 引用了不存在的模板 {tpl_name}")
        vars_map = spec.pop("$vars", {})
        base = _substitute_vars(templates[tpl_name], vars_map, context=f"{opt_name}<-{tpl_name}")
        # 若模板本身也通过 `$use` 继承，递归展开后再合并实例级覆写项。
        if "$use" in base:
            base = _resolve_option_spec(base, templates, opt_name=opt_name, depth=depth + 1)
        spec = _merge_override(base, spec)

    kind = spec.pop("$kind", None)
    if kind is None:
        return spec
    if kind == "switch":
        return _expand_switch(spec, opt_name=opt_name)
    if kind == "input":
        return _expand_input(spec, opt_name=opt_name)
    if kind == "select":
        return _expand_select(spec, opt_name=opt_name)
    raise ValueError(f"选项 {opt_name}: 不支持的 $kind={kind!r}")


def _compile_options(src_dir: Path, build_cfg: dict[str, Any]) -> dict[str, dict[str, Any]]:
    tpl_doc = _load_json(src_dir / build_cfg["templates_file"])
    templates: dict[str, dict[str, Any]] = tpl_doc.get("templates", {})
    bundles: dict[str, dict[str, dict[str, Any]]] = tpl_doc.get("bundles", {})

    compiled: dict[str, dict[str, Any]] = {}

    def _put(name: str, resolved: dict[str, Any], source_file: str) -> None:
        if name in compiled:
            raise ValueError(f"选项名重复定义: {name}（在 {source_file} 中重复出现）")
        compiled[name] = resolved

    for rel_path in build_cfg["option_files"]:
        doc = _load_json(src_dir / rel_path)
        if not isinstance(doc, dict):
            raise ValueError(f"选项文件 {rel_path} 顶层必须为 JSON 对象")

        for key, value in doc.items():
            if key == "$bundles":
                if not isinstance(value, list):
                    raise ValueError(f"选项文件 {rel_path}: $bundles 必须为数组")
                for b_entry in value:
                    bundle_name = b_entry["bundle"]
                    if bundle_name not in bundles:
                        raise ValueError(f"{rel_path}: 引用了不存在的模板套件 {bundle_name}")
                    prefix = b_entry["prefix"]
                    vars_map = {"prefix": prefix, **b_entry.get("vars", {})}
                    overrides: dict[str, dict[str, Any]] = b_entry.get("overrides", {})
                    exclude = set(b_entry.get("exclude", []))

                    for suffix, raw_member in bundles[bundle_name].items():
                        if suffix in exclude:
                            continue
                        opt_name = f"{prefix}_{suffix}"
                        member = copy.deepcopy(raw_member)
                        if "$use" in member:
                            merged_vars = {**vars_map, **member.get("$vars", {})}
                            member["$vars"] = _substitute_vars(
                                merged_vars, vars_map, context=f"{opt_name}<-bundle:{bundle_name}"
                            )
                            # 成员内除 $use/$vars 外的字段也支持变量替换
                            extra_fields = {
                                mk: mv for mk, mv in member.items() if mk not in ("$use", "$vars")
                            }
                            if extra_fields:
                                extra_sub = _substitute_vars(
                                    extra_fields, vars_map, context=f"{opt_name}<-bundle:{bundle_name}"
                                )
                                for mk, mv in extra_sub.items():
                                    member[mk] = mv
                            if suffix in overrides:
                                member = _merge_override(member, overrides[suffix])
                            resolved = _resolve_option_spec(member, templates, opt_name=opt_name)
                        else:
                            expanded_member = _substitute_vars(
                                member, vars_map, context=f"{opt_name}<-bundle:{bundle_name}"
                            )
                            if suffix in overrides:
                                expanded_member = _merge_override(expanded_member, overrides[suffix])
                            resolved = _resolve_option_spec(
                                expanded_member, templates, opt_name=opt_name
                            )
                        _put(opt_name, resolved, rel_path)
                continue

            resolved = _resolve_option_spec(value, templates, opt_name=key)
            _put(key, resolved, rel_path)

    return compiled


def _compile_tasks(src_dir: Path, build_cfg: dict[str, Any]) -> list[dict[str, Any]]:
    tasks_by_name: dict[str, dict[str, Any]] = {}
    for rel_path in build_cfg["task_files"]:
        doc = _load_json(src_dir / rel_path)
        if not isinstance(doc, list):
            raise ValueError(f"任务文件 {rel_path} 顶层必须为 JSON 数组")
        for task in doc:
            name = task.get("name")
            if not name:
                raise ValueError(f"任务文件 {rel_path} 存在缺少 name 的任务条目")
            if name in tasks_by_name:
                raise ValueError(f"任务名重复定义: {name}（在 {rel_path} 中重复出现）")
            maturity = task.get("maturity")
            if maturity not in VALID_MATURITIES:
                raise ValueError(
                    f"任务 {name} 缺少合法 maturity 字段（期望 {sorted(VALID_MATURITIES)}，实测 {maturity!r}）"
                )
            tasks_by_name[name] = task

    task_order: list[str] = build_cfg["task_order"]
    if len(task_order) != len(set(task_order)):
        raise ValueError("meta.json $build.task_order 包含重复任务名")

    missing_defs = [name for name in task_order if name not in tasks_by_name]
    extra_defs = [name for name in tasks_by_name if name not in set(task_order)]
    if missing_defs or extra_defs:
        raise ValueError(
            f"任务清单不一致: 缺少定义={missing_defs}，未编入 task_order={extra_defs}"
        )

    return [tasks_by_name[name] for name in task_order]


def _validate_compiled(result: dict[str, Any]) -> None:
    """编译期完整性守门：校验所有任务、选项引用与预设引用闭环。"""
    if result.get("interface_version") != 2:
        raise ValueError(f"interface_version 必须为 2，实测 {result.get('interface_version')!r}")

    options = result["option"]
    tasks = result["task"]
    task_names = {t["name"] for t in tasks}

    for gopt in result.get("global_option", []):
        if gopt not in options:
            raise ValueError(f"global_option 引用了不存在的选项: {gopt}")

    for task in tasks:
        for opt_name in task.get("option", []):
            if opt_name not in options:
                raise ValueError(f"任务 {task['name']} 引用了不存在的选项: {opt_name}")

    for opt_name, opt_def in options.items():
        for case in opt_def.get("cases", []):
            for sub_opt in case.get("option", []):
                if sub_opt not in options:
                    raise ValueError(
                        f"选项 {opt_name} 分支 {case.get('name')} 引用了不存在的子选项: {sub_opt}"
                    )

    for preset in result.get("preset", []):
        for pt in preset.get("task", []):
            tname = pt.get("name")
            if tname not in task_names:
                raise ValueError(f"预设 {preset.get('name')} 引用了不存在的任务: {tname}")
            for opt_name in pt.get("option", {}).keys():
                if opt_name not in options:
                    raise ValueError(
                        f"预设 {preset.get('name')} 任务 {tname} 引用了不存在的选项: {opt_name}"
                    )


def _load_case_descriptions(
    path: Path,
    options: dict[str, dict[str, Any]],
) -> dict[tuple[str, str], tuple[str, str]]:
    """加载并严格校验 `case_descriptions.json`，确保所有 `(option, case)` 真实存在于编译结果。"""
    doc = _load_json(path)
    _assert_no_urls(doc, path.name)
    if not isinstance(doc, dict) or doc.get("schema_version") != 1:
        raise ValueError(f"{path.name}: 顶层必须为 schema_version == 1 的 JSON 对象")
    raw_cases = doc.get("cases")
    if not isinstance(raw_cases, dict):
        raise ValueError(f"{path.name}: 缺少 cases 对象")

    result: dict[tuple[str, str], tuple[str, str]] = {}
    for opt_name, case_map in raw_cases.items():
        if opt_name not in options:
            raise ValueError(f"{path.name}: 选项 {opt_name!r} 不存在于编译后的 interface.json")
        if not isinstance(case_map, dict):
            raise ValueError(f"{path.name}: cases[{opt_name!r}] 必须为对象")
        valid_case_names = {str(c.get("name", "")) for c in options[opt_name].get("cases", [])}
        for case_name, pair in case_map.items():
            if case_name not in valid_case_names:
                raise ValueError(
                    f"{path.name}: 选项 {opt_name!r} 不存在分支 {case_name!r}（合法: {sorted(valid_case_names)}）"
                )
            if not isinstance(pair, dict):
                raise ValueError(f"{path.name}: {opt_name}.{case_name} 必须为 {{zh, en}} 对象")
            zh_val = pair.get("zh")
            en_val = pair.get("en")
            if not isinstance(zh_val, str) or not zh_val.strip():
                raise ValueError(f"{path.name}: {opt_name}.{case_name}.zh 不能为空")
            if not isinstance(en_val, str) or not en_val.strip():
                raise ValueError(f"{path.name}: {opt_name}.{case_name}.en 不能为空")
            if _CJK_PATTERN.search(en_val):
                raise ValueError(f"{path.name}: {opt_name}.{case_name}.en 不得残留中文: {en_val!r}")
            for lang_name, txt in (("zh", zh_val.strip()), ("en", en_val.strip())):
                if txt.startswith(_EXPLICIT_PATH_PREFIXES):
                    raise ValueError(
                        f"{path.name}: {opt_name}.{case_name}.{lang_name} 不得以路径前缀开头: {txt!r}"
                    )
            result[(opt_name, case_name)] = (zh_val.strip(), en_val.strip())
    return result


def _collect_dollar_refs(obj: Any) -> set[str]:
    refs: set[str] = set()

    def _walk(node: Any) -> None:
        if isinstance(node, dict):
            for v in node.values():
                _walk(v)
        elif isinstance(node, list):
            for item in node:
                _walk(item)
        elif isinstance(node, str) and node.startswith("$") and len(node) > 1:
            refs.add(node[1:])

    _walk(obj)
    return refs


def resolve_interface_locale(interface_doc: dict[str, Any], locale_map: dict[str, str]) -> dict[str, Any]:
    """将含 `$key` 的 PI V2 interface 字典按给定语言表物化为纯文本字典（供测试与 SSOT 复用）。"""

    def _walk(node: Any) -> Any:
        if isinstance(node, dict):
            return {k: _walk(v) for k, v in node.items()}
        if isinstance(node, list):
            return [_walk(item) for item in node]
        if isinstance(node, str) and node.startswith("$") and len(node) > 1:
            key = node[1:]
            if key not in locale_map:
                raise ValueError(f"翻译表缺失 $key 引用: {key}")
            return locale_map[key]
        return node

    return _walk(interface_doc)


def _apply_i18n_and_case_descriptions(
    base_doc: dict[str, Any],
    *,
    en_overlay: dict[str, Any] | None,
    case_descriptions: dict[tuple[str, str], tuple[str, str]],
) -> tuple[dict[str, Any], dict[str, str] | None, dict[str, str] | None]:
    """注入 `cases[].description`，并在提供 `en_overlay` 时激活 PI V2 原生 `$key` 多语输出。"""
    doc = copy.deepcopy(base_doc)

    if en_overlay is None:
        # 未启用英文覆盖层时仍支持纯中文模式注入 case description
        for (opt_name, case_name), (zh_desc, _) in case_descriptions.items():
            for case_obj in doc["option"][opt_name].get("cases", []):
                if case_obj.get("name") == case_name:
                    case_obj["description"] = zh_desc
        return doc, None, None

    _assert_no_urls(en_overlay, "en_overlay.json")
    if not isinstance(en_overlay, dict) or en_overlay.get("schema_version") != 1:
        raise ValueError("en_overlay.json: 顶层必须为 schema_version == 1 的 JSON 对象")

    ov_meta: dict[str, str] = en_overlay.get("meta", {}) if isinstance(en_overlay.get("meta"), dict) else {}
    ov_controllers: dict[str, dict[str, str]] = (
        en_overlay.get("controllers", {}) if isinstance(en_overlay.get("controllers"), dict) else {}
    )
    ov_resources: dict[str, dict[str, str]] = (
        en_overlay.get("resources", {}) if isinstance(en_overlay.get("resources"), dict) else {}
    )
    ov_groups: dict[str, dict[str, Any]] = en_overlay.get("groups", {})
    ov_tasks: dict[str, dict[str, Any]] = en_overlay.get("tasks", {})
    ov_presets: dict[str, dict[str, Any]] = en_overlay.get("presets", {})
    ov_options: dict[str, dict[str, Any]] = en_overlay.get("options", {})
    ov_case_labels: dict[str, str] = en_overlay.get("case_labels", {})
    ov_input_labels: dict[str, str] = en_overlay.get("input_labels", {})
    ov_input_descs: dict[str, str] = (
        en_overlay.get("input_descriptions", {}) if isinstance(en_overlay.get("input_descriptions"), dict) else {}
    )
    ov_pattern_msgs: dict[str, str] = (
        en_overlay.get("pattern_msgs", {}) if isinstance(en_overlay.get("pattern_msgs"), dict) else {}
    )

    zh_locale: dict[str, str] = {}
    en_locale: dict[str, str] = {}
    missing_en: list[str] = []

    def _register(key: str, zh_val: str, en_val: str | None, *, is_description: bool = False) -> str:
        resolved_en = en_val.strip() if isinstance(en_val, str) and en_val.strip() else None
        if resolved_en is None:
            if not _CJK_PATTERN.search(zh_val):
                resolved_en = zh_val
            else:
                missing_en.append(f"{key} (zh={zh_val[:40]!r})")
                return f"${key}"
        if _CJK_PATTERN.search(resolved_en):
            raise ValueError(f"en_overlay 英文译文残留中文 [{key}]: {resolved_en!r}")
        if _URL_PATTERN.search(zh_val) or _URL_PATTERN.search(resolved_en):
            raise ValueError(f"locale 词条禁止包含 http(s):// URL [{key}]")
        if is_description:
            if zh_val.startswith(_EXPLICIT_PATH_PREFIXES) or resolved_en.startswith(_EXPLICIT_PATH_PREFIXES):
                raise ValueError(f"description 词条禁止以显式路径前缀开头 [{key}]")
        if key in zh_locale and (zh_locale[key] != zh_val or en_locale[key] != resolved_en):
            raise ValueError(f"重复且冲突的 locale 键: {key}")
        zh_locale[key] = zh_val
        en_locale[key] = resolved_en
        return f"${key}"

    # 在 version 之后插入标准 PI V2 languages 声明（zh-CN 在前作为默认回退，en 精确匹配 AppLanguagePolicy）
    reordered: dict[str, Any] = {}
    languages_inserted = False
    for k, v in doc.items():
        reordered[k] = v
        if k == "version":
            reordered["languages"] = {
                "zh-CN": "./locales/zh-cn.json",
                "en": "./locales/en.json",
            }
            languages_inserted = True
    if not languages_inserted:
        reordered["languages"] = {
            "zh-CN": "./locales/zh-cn.json",
            "en": "./locales/en.json",
        }
    doc = reordered

    # 1) 顶层可本地化字段（welcome[] 保持直出以兼容 TelemetryBoundaryTest，name/version/license/github 保持不变）
    if isinstance(doc.get("description"), str) and doc["description"]:
        en_val = ov_meta.get("description") or _BUILTIN_EN_META.get("description")
        doc["description"] = _register("meta.description", doc["description"], en_val, is_description=True)
    if isinstance(doc.get("contact"), str) and doc["contact"]:
        en_val = ov_meta.get("contact") or _BUILTIN_EN_META.get("contact")
        doc["contact"] = _register("meta.contact", doc["contact"], en_val, is_description=True)

    # 2) controller[]
    for ctrl in doc.get("controller", []):
        cname = str(ctrl["name"])
        ov_c = ov_controllers.get(cname, {})
        builtin_c = _BUILTIN_EN_CONTROLLERS.get(cname, {})
        if isinstance(ctrl.get("label"), str) and ctrl["label"]:
            ctrl["label"] = _register(
                f"controller.{cname}.label",
                ctrl["label"],
                ov_c.get("label") or builtin_c.get("label"),
            )
        if isinstance(ctrl.get("description"), str) and ctrl["description"]:
            ctrl["description"] = _register(
                f"controller.{cname}.description",
                ctrl["description"],
                ov_c.get("description") or builtin_c.get("description"),
                is_description=True,
            )

    # 3) resource[]
    for res in doc.get("resource", []):
        rname = str(res["name"])
        ov_r = ov_resources.get(rname, {})
        builtin_r = _BUILTIN_EN_RESOURCES.get(rname, {})
        if isinstance(res.get("label"), str) and res["label"]:
            res["label"] = _register(
                f"resource.{rname}.label",
                res["label"],
                ov_r.get("label") or builtin_r.get("label"),
            )
        if isinstance(res.get("description"), str) and res["description"]:
            res["description"] = _register(
                f"resource.{rname}.description",
                res["description"],
                ov_r.get("description") or builtin_r.get("description"),
                is_description=True,
            )

    # 4) group[]
    for grp in doc.get("group", []):
        gname = str(grp["name"])
        ov_g = ov_groups.get(gname, {}) if isinstance(ov_groups.get(gname), dict) else {}
        if isinstance(grp.get("label"), str) and grp["label"]:
            grp["label"] = _register(f"group.{gname}.label", grp["label"], ov_g.get("label"))
        if isinstance(grp.get("description"), str) and grp["description"]:
            grp["description"] = _register(
                f"group.{gname}.description",
                grp["description"],
                ov_g.get("description"),
                is_description=True,
            )

    # 5) task[]
    for task in doc.get("task", []):
        tname = str(task["name"])
        ov_t = ov_tasks.get(tname, {}) if isinstance(ov_tasks.get(tname), dict) else {}
        if isinstance(task.get("label"), str) and task["label"]:
            task["label"] = _register(f"task.{tname}.label", task["label"], ov_t.get("label"))
        if isinstance(task.get("description"), str) and task["description"]:
            task["description"] = _register(
                f"task.{tname}.description",
                task["description"],
                ov_t.get("description"),
                is_description=True,
            )

    # 6) preset[]
    for preset in doc.get("preset", []):
        pname = str(preset["name"])
        ov_p = ov_presets.get(pname, {}) if isinstance(ov_presets.get(pname), dict) else {}
        if isinstance(preset.get("label"), str) and preset["label"]:
            preset["label"] = _register(f"preset.{pname}.label", preset["label"], ov_p.get("label"))
        if isinstance(preset.get("description"), str) and preset["description"]:
            preset["description"] = _register(
                f"preset.{pname}.description",
                preset["description"],
                ov_p.get("description"),
                is_description=True,
            )

    # 7) option{} + cases[].label + cases[].description + inputs[]
    for opt_name, opt_def in doc.get("option", {}).items():
        ov_o = ov_options.get(opt_name, {}) if isinstance(ov_options.get(opt_name), dict) else {}
        if isinstance(opt_def.get("label"), str) and opt_def["label"]:
            opt_def["label"] = _register(f"option.{opt_name}.label", opt_def["label"], ov_o.get("label"))
        if isinstance(opt_def.get("description"), str) and opt_def["description"]:
            opt_def["description"] = _register(
                f"option.{opt_name}.description",
                opt_def["description"],
                ov_o.get("description"),
                is_description=True,
            )

        ov_o_cases = ov_o.get("cases", {}) if isinstance(ov_o.get("cases"), dict) else {}
        for case_obj in opt_def.get("cases", []):
            cname = str(case_obj["name"])
            if isinstance(case_obj.get("label"), str) and case_obj["label"]:
                raw_clabel = case_obj["label"]
                ov_case_entry = ov_o_cases.get(cname, {})
                en_clabel = (
                    ov_case_entry.get("label")
                    if isinstance(ov_case_entry, dict)
                    else (ov_case_entry if isinstance(ov_case_entry, str) else None)
                ) or ov_case_labels.get(raw_clabel)
                case_obj["label"] = _register(
                    f"option.{opt_name}.case.{cname}.label",
                    raw_clabel,
                    en_clabel,
                )
            if (opt_name, cname) in case_descriptions:
                zh_cdesc, en_cdesc = case_descriptions[(opt_name, cname)]
                case_obj["description"] = _register(
                    f"option.{opt_name}.case.{cname}.description",
                    zh_cdesc,
                    en_cdesc,
                    is_description=True,
                )

        ov_o_inputs = ov_o.get("inputs", {}) if isinstance(ov_o.get("inputs"), dict) else {}
        for inp in opt_def.get("inputs", []):
            iname = str(inp["name"])
            ov_inp_entry = ov_o_inputs.get(iname, {})
            if isinstance(inp.get("label"), str) and inp["label"]:
                raw_ilabel = inp["label"]
                en_ilabel = (
                    ov_inp_entry.get("label")
                    if isinstance(ov_inp_entry, dict)
                    else (ov_inp_entry if isinstance(ov_inp_entry, str) else None)
                ) or ov_input_labels.get(raw_ilabel)
                inp["label"] = _register(
                    f"option.{opt_name}.input.{iname}.label",
                    raw_ilabel,
                    en_ilabel,
                )
            if isinstance(inp.get("description"), str) and inp["description"]:
                raw_idesc = inp["description"]
                en_idesc = (
                    (ov_inp_entry.get("description") if isinstance(ov_inp_entry, dict) else None)
                    or ov_input_descs.get(raw_idesc)
                    or _BUILTIN_EN_INPUT_DESCRIPTIONS.get(raw_idesc)
                )
                inp["description"] = _register(
                    f"option.{opt_name}.input.{iname}.description",
                    raw_idesc,
                    en_idesc,
                    is_description=True,
                )
            if isinstance(inp.get("pattern_msg"), str) and inp["pattern_msg"]:
                raw_pmsg = inp["pattern_msg"]
                en_pmsg = (
                    (ov_inp_entry.get("pattern_msg") if isinstance(ov_inp_entry, dict) else None)
                    or ov_pattern_msgs.get(raw_pmsg)
                    or _translate_builtin_pattern_msg(raw_pmsg)
                )
                inp["pattern_msg"] = _register(
                    f"option.{opt_name}.input.{iname}.pattern_msg",
                    raw_pmsg,
                    en_pmsg,
                )

    if missing_en:
        sample = "; ".join(missing_en[:10])
        raise ValueError(f"en_overlay.json 缺少 {len(missing_en)} 项英文翻译: {sample}")

    # 完整性强守门：interface.json 全部 $key 引用与双语 locale 键集 100% 相等
    refs = _collect_dollar_refs(doc)
    if refs != set(zh_locale) or refs != set(en_locale):
        raise ValueError(
            f"$key 引用与 locale 键集不一致: refs={len(refs)}, zh={len(zh_locale)}, en={len(en_locale)}"
        )

    return doc, zh_locale, en_locale


def build_interface_dict(src_dir: Path) -> dict[str, Any]:
    """从模块化源码目录编译基础 PI V2 interface 字典对象（不含外部 i18n 覆写）。"""
    meta = _load_json(src_dir / "meta.json")
    if "$build" not in meta:
        raise ValueError("meta.json 缺少 $build 构建清单配置")
    build_cfg = meta["$build"]

    tasks = _compile_tasks(src_dir, build_cfg)
    options = _compile_options(src_dir, build_cfg)
    presets = _load_json(src_dir / build_cfg["presets_file"])

    result: dict[str, Any] = {}
    for k, v in meta.items():
        if k == "$build":
            continue
        result[k] = copy.deepcopy(v)
    result["task"] = tasks
    result["option"] = options
    result["preset"] = presets

    _validate_compiled(result)
    return result


def build_interface_bundle(
    src_dir: Path,
    *,
    i18n_dir: Path | None = None,
) -> tuple[dict[str, Any], dict[str, str] | None, dict[str, str] | None]:
    """编译完整 PI V2 interface 字典及可选双语 locale 字典 `(interface, zh_locale, en_locale)`。"""
    base_doc = build_interface_dict(src_dir)
    if i18n_dir is None or not i18n_dir.is_dir():
        return base_doc, None, None

    case_desc_path = i18n_dir / "case_descriptions.json"
    en_overlay_path = i18n_dir / "en_overlay.json"

    case_descs = (
        _load_case_descriptions(case_desc_path, base_doc["option"])
        if case_desc_path.is_file()
        else {}
    )
    en_overlay = _load_json(en_overlay_path) if en_overlay_path.is_file() else None

    if en_overlay is None and not case_descs:
        return base_doc, None, None

    return _apply_i18n_and_case_descriptions(
        base_doc,
        en_overlay=en_overlay,
        case_descriptions=case_descs,
    )


def render_interface_json(data: dict[str, Any]) -> str:
    """确定性序列化为 UTF-8 无 BOM、2 空格缩进、尾部含单个换行符的 JSON 文本。"""
    return json.dumps(data, ensure_ascii=False, indent=2) + "\n"


def render_locale_json(locale_map: dict[str, str]) -> str:
    """确定性按键排序序列化 locale JSON（UTF-8 无 BOM、2 空格缩进、纯 LF）。"""
    return json.dumps(locale_map, ensure_ascii=False, indent=2, sort_keys=True) + "\n"


def _check_file_matches(path: Path, expected_text: str) -> str | None:
    if not path.is_file():
        return f"目标文件不存在: {path}"
    existing_bytes = path.read_bytes()
    if existing_bytes.startswith(b"\xef\xbb\xbf"):
        return f"{path} 严禁包含 UTF-8 BOM。"
    normalized_bytes = existing_bytes.replace(b"\r\n", b"\n")
    expected_bytes = expected_text.encode("utf-8")
    if normalized_bytes != expected_bytes:
        return (
            f"{path} 与源码编译结果存在漂移 "
            f"(磁盘 {len(normalized_bytes)}B vs 编译 {len(expected_bytes)}B)"
        )
    return None


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="将 config/interface_src/ 模块化源码编译为 resource/interface.json 与可选 locales/*.json"
    )
    repo_root = Path(__file__).resolve().parent.parent
    parser.add_argument(
        "--src",
        type=Path,
        default=repo_root / "config" / "interface_src",
        help="模块化源码根目录（默认 config/interface_src）",
    )
    parser.add_argument(
        "--out",
        type=Path,
        default=repo_root / "resource" / "interface.json",
        help="编译输出路径（默认 resource/interface.json）",
    )
    parser.add_argument(
        "--i18n-dir",
        type=Path,
        default=repo_root / "config" / "docs_src" / "i18n",
        help="多语覆写与分支说明目录（默认 config/docs_src/i18n，文件存在时自动启用）",
    )
    parser.add_argument(
        "--locales-dir",
        type=Path,
        default=None,
        help="双语 locale 输出目录（默认 <out所在目录>/locales）",
    )
    parser.add_argument(
        "--check",
        action="store_true",
        help="仅校验磁盘目标文件与模块化源码编译结果是否完全一致，不写盘",
    )
    args = parser.parse_args(argv)

    locales_dir = args.locales_dir or (args.out.parent / "locales")
    compiled, zh_locale, en_locale = build_interface_bundle(args.src, i18n_dir=args.i18n_dir)
    rendered = render_interface_json(compiled)

    targets: list[tuple[Path, str]] = [(args.out, rendered)]
    if zh_locale is not None and en_locale is not None:
        targets.append((locales_dir / "zh-cn.json", render_locale_json(zh_locale)))
        targets.append((locales_dir / "en.json", render_locale_json(en_locale)))

    if args.check:
        failures: list[str] = []
        for path, expected_text in targets:
            err = _check_file_matches(path, expected_text)
            if err:
                failures.append(err)
        if failures:
            for msg in failures:
                print(f"[FAIL] {msg}", file=sys.stderr)
            print("请运行 python scripts/build_interface_json.py 重新生成。", file=sys.stderr)
            return 1
        locale_note = f", {len(zh_locale)} i18n 键" if zh_locale is not None else ""
        print(
            f"[OK] {args.out} 零漂移校验通过 "
            f"({len(compiled['task'])} 任务, {len(compiled['option'])} 选项, "
            f"{len(rendered.splitlines())} 行{locale_note})"
        )
        return 0

    for path, text in targets:
        path.parent.mkdir(parents=True, exist_ok=True)
        with path.open("w", encoding="utf-8", newline="\n") as fp:
            fp.write(text)

    locale_note = f", {len(zh_locale)} i18n 键 -> {locales_dir}" if zh_locale is not None else ""
    print(
        f"[OK] 已生成 {args.out} "
        f"({len(compiled['task'])} 任务, {len(compiled['option'])} 选项, "
        f"{len(rendered.splitlines())} 行{locale_note})"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
