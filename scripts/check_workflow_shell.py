#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""对 .github/workflows/*.yml 里每个 run: 脚本做 bash 语法检查。

YAML 能解析不代表 shell 能跑：run 块里 `[[ ]]`、`< <(...)` 这类 bashism 只有交给 bash 才看得
出括号/引号是否配平。CI 上语法错误的代价是一次完整构建后才发现，这里提前拦掉。

用法:
    python scripts/check_workflow_shell.py
    python scripts/check_workflow_shell.py .github/workflows/release.yml
"""

import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

import yaml

# CI 里 run: 的默认 shell 是 bash；Windows runner 上 pwsh 的步骤用 shell: pwsh 显式声明，
# 这里只检查 bash 那部分
BASH_ALIKE = {None, "bash"}

EXPR_RE = re.compile(r"\$\{\{(.*?)\}\}", re.S)
CTX_RE = re.compile(r"\b(github|env|vars|job|jobs|steps|runner|secrets|strategy|matrix|needs|inputs)\.")

# 对齐 GitHub Actions 官方上下文可用域，提前拦截诸如在 job.env 中误用 runner.temp 导致的 0 秒工作流解析失败
ALLOWED_CONTEXTS = {
    "workflow.env": frozenset({"github", "vars", "secrets", "inputs"}),
    "job.name": frozenset({"github", "needs", "strategy", "matrix", "vars", "inputs"}),
    "job.if": frozenset({"github", "needs", "vars", "inputs"}),
    "job.env": frozenset({"github", "needs", "strategy", "matrix", "vars", "secrets", "inputs"}),
    "job.with": frozenset({"github", "needs", "strategy", "matrix", "vars", "inputs"}),
    "job.outputs": frozenset({"github", "needs", "strategy", "matrix", "vars", "steps", "runner", "env", "job", "inputs"}),
    "step.if": frozenset({"github", "needs", "strategy", "matrix", "vars", "job", "runner", "env", "steps", "inputs"}),
    "step.env": frozenset({"github", "needs", "strategy", "matrix", "vars", "job", "runner", "env", "steps", "secrets", "inputs"}),
    "step.with": frozenset({"github", "needs", "strategy", "matrix", "vars", "job", "runner", "env", "steps", "secrets", "inputs"}),
}


def check_context_scopes(doc: dict, filename: str) -> list[str]:
    """校验 workflow / job / step 各域内 ${{ ... }} 表达式引用的上下文是否合法。"""
    errors: list[str] = []

    def inspect_node(val, scope: str, where: str) -> None:
        if isinstance(val, str):
            for match in EXPR_RE.finditer(val):
                expr = match.group(1)
                for ctx_match in CTX_RE.finditer(expr):
                    ctx = ctx_match.group(1)
                    if ctx not in ALLOWED_CONTEXTS[scope]:
                        errors.append(
                            f"{filename} {where} ({scope}): 不允许引用上下文 '{ctx}' -> {{{{{expr.strip()}}}}}"
                        )
        elif isinstance(val, dict):
            for k, v in val.items():
                inspect_node(v, scope, f"{where}.{k}")
        elif isinstance(val, list):
            for idx, v in enumerate(val):
                inspect_node(v, scope, f"{where}[{idx}]")

    if isinstance(doc, dict):
        if "env" in doc:
            inspect_node(doc["env"], "workflow.env", "env")
        jobs = doc.get("jobs") or {}
        if isinstance(jobs, dict):
            for jid, job in jobs.items():
                if not isinstance(job, dict):
                    continue
                for fld, sc in (
                    ("name", "job.name"),
                    ("if", "job.if"),
                    ("env", "job.env"),
                    ("with", "job.with"),
                    ("outputs", "job.outputs"),
                ):
                    if fld in job:
                        inspect_node(job[fld], sc, f"jobs.{jid}.{fld}")
                for idx, step in enumerate(job.get("steps") or []):
                    if not isinstance(step, dict):
                        continue
                    sname = step.get("name") or f"step[{idx}]"
                    for fld, sc in (("if", "step.if"), ("env", "step.env"), ("with", "step.with")):
                        if fld in step:
                            inspect_node(step[fld], sc, f"jobs.{jid}.{sname}.{fld}")
    return errors


def walk_run_blocks(node, path=""):
    """递归找 {shell, run} 组合，带上 job/step 位置便于定位"""
    if isinstance(node, dict):
        run = node.get("run")
        shell = node.get("shell")
        if isinstance(run, str) and shell in BASH_ALIKE:
            name = node.get("name") or node.get("uses") or "<unnamed>"
            yield f"{path} :: {name}", run
        for key, value in node.items():
            yield from walk_run_blocks(value, f"{path}.{key}" if path else str(key))
    elif isinstance(node, list):
        for index, item in enumerate(node):
            yield from walk_run_blocks(item, f"{path}[{index}]")


def check(script: str) -> str | None:
    with tempfile.NamedTemporaryFile("w", suffix=".sh", delete=False, encoding="utf-8", newline="\n") as handle:
        handle.write(script)
        temp_path = handle.name
    try:
        proc = subprocess.run(
            [bash_executable(), "-n", temp_path],
            capture_output=True,
            text=True,
            errors="replace",
        )
        if proc.returncode == 0:
            return None
        detail = (proc.stderr or proc.stdout).replace(temp_path, "<script>").strip()
        return detail or f"bash -n 退出码 {proc.returncode}"
    finally:
        Path(temp_path).unlink(missing_ok=True)


def bash_executable() -> str:
    """Windows 上 system32\\bash.exe 是 WSL，看不到 C:\\Users\\... 的临时文件，
    所以优先用 Git for Windows 的 MSYS bash（与 CI 上的 bash 语义一致）"""
    if sys.platform == "win32":
        for candidate in (
            Path(os.environ.get("ProgramFiles", r"C:\Program Files")) / "Git" / "bin" / "bash.exe",
            Path(os.environ.get("ProgramFiles(x86)", r"C:\Program Files (x86)")) / "Git" / "bin" / "bash.exe",
            Path(os.environ.get("LOCALAPPDATA", "")) / "Programs" / "Git" / "bin" / "bash.exe",
        ):
            if candidate.is_file():
                return str(candidate)
    return "bash"


def main(argv: list[str]) -> int:
    root = Path(__file__).resolve().parent.parent
    targets = [Path(a) for a in argv[1:]] or sorted((root / ".github" / "workflows").glob("*.yml"))
    total = 0
    failures = 0
    ctx_failures = 0
    for path in targets:
        if not path.is_absolute():
            path = root / path
        doc = yaml.safe_load(path.read_text(encoding="utf-8"))
        for err in check_context_scopes(doc, path.name):
            ctx_failures += 1
            print(f"[FAIL] {err}")
        for location, script in walk_run_blocks(doc):
            total += 1
            problem = check(script)
            if problem:
                failures += 1
                print(f"[FAIL] {path.name} {location}")
                for line in problem.splitlines():
                    print(f"       {line}")
    if failures or ctx_failures:
        print(f"\n{failures} 个 run 块 shell 语法不通过（共 {total} 个），{ctx_failures} 处上下文作用域错误")
        return 1
    print(f"[OK] {total} 个 run 块 bash 语法及全部上下文作用域校验通过（{len(targets)} 个 workflow）")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
