#!/usr/bin/env python3
"""模块化编译 `config/interface_src/` 为标准 MAA Project Interface V2 `resource/interface.json`。

支持：
1. 默认模式：确定性生成 `resource/interface.json`（UTF-8 无 BOM、2 空格缩进、尾部换行）。
2. `--check` 模式：在内存中编译并与磁盘目标文件逐字节比对，发生漂移时返回退出码 1。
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


def _load_json(path: Path) -> Any:
    with path.open("r", encoding="utf-8") as fp:
        return json.load(fp)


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


def build_interface_dict(src_dir: Path) -> dict[str, Any]:
    """从模块化源码目录编译完整的 PI V2 interface 字典对象。"""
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


def render_interface_json(data: dict[str, Any]) -> str:
    """确定性序列化为 UTF-8 无 BOM、2 空格缩进、尾部含单个换行符的 JSON 文本。"""
    return json.dumps(data, ensure_ascii=False, indent=2) + "\n"


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="将 config/interface_src/ 模块化源码编译为 resource/interface.json"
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
        "--check",
        action="store_true",
        help="仅校验磁盘目标文件与模块化源码编译结果是否完全一致，不写盘",
    )
    args = parser.parse_args(argv)

    compiled = build_interface_dict(args.src)
    rendered = render_interface_json(compiled)

    if args.check:
        if not args.out.is_file():
            print(f"[FAIL] 目标文件不存在: {args.out}", file=sys.stderr)
            return 1
        existing_bytes = args.out.read_bytes()
        if existing_bytes.startswith(b"\xef\xbb\xbf"):
            print(f"[FAIL] {args.out} 严禁包含 UTF-8 BOM。", file=sys.stderr)
            return 1
        # Windows worktree 在 core.autocrlf=true 下可能检出 CRLF；校验前统一归一换行，仍严格拦截 BOM 与任何内容/空白漂移
        normalized_bytes = existing_bytes.replace(b"\r\n", b"\n")
        expected_bytes = rendered.encode("utf-8")
        if normalized_bytes != expected_bytes:
            print(
                f"[FAIL] {args.out} 与 {args.src} 编译结果存在漂移 "
                f"(磁盘 {len(normalized_bytes)}B vs 编译 {len(expected_bytes)}B)，"
                "请运行 python scripts/build_interface_json.py 重新生成。",
                file=sys.stderr,
            )
            return 1
        print(
            f"[OK] {args.out} 零漂移校验通过 "
            f"({len(compiled['task'])} 任务, {len(compiled['option'])} 选项, "
            f"{len(rendered.splitlines())} 行)"
        )
        return 0

    args.out.parent.mkdir(parents=True, exist_ok=True)
    with args.out.open("w", encoding="utf-8", newline="\n") as fp:
        fp.write(rendered)
    print(
        f"[OK] 已生成 {args.out} "
        f"({len(compiled['task'])} 任务, {len(compiled['option'])} 选项, "
        f"{len(rendered.splitlines())} 行)"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
