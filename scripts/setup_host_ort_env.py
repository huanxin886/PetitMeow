#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""定位 Python ONNX Runtime 的 C API 动态库并写入 GITHUB_ENV（供 Linux CI 宿主机单测与 Sanitizer 共用）。"""
from __future__ import annotations

import argparse
import os
import sys
from pathlib import Path


def resolve_ort_library(capi_dir: Path) -> Path:
    """在 onnxruntime/capi 目录下定位主共享库，跳过 providers 共享库。"""
    if not capi_dir.is_dir():
        raise FileNotFoundError(f"未找到 onnxruntime capi 目录：{capi_dir}")

    # Linux wheel 通常仅提供带版本号的主动态库 libonnxruntime.so.*，需排除 providers 共享库
    candidates = sorted(
        p for p in capi_dir.glob("libonnxruntime.so.*")
        if p.is_file() and "providers" not in p.name
    )
    if not candidates:
        fallback = capi_dir / "libonnxruntime.so"
        if fallback.is_file():
            candidates = [fallback]

    if not candidates:
        found = sorted(p.name for p in capi_dir.iterdir())
        raise FileNotFoundError(f"未在 {capi_dir} 找到 libonnxruntime.so（现有文件：{found}）")

    return candidates[0].resolve()


def write_github_env(ort_lib: Path, github_env_path: Path | None, old_ld: str) -> tuple[str, str]:
    """计算 PETIT_ORT_LIB 与 LD_LIBRARY_PATH，若提供 github_env_path 则追加写入。"""
    ort_dir = str(ort_lib.parent)
    new_ld = f"{ort_dir}:{old_ld}" if old_ld else ort_dir
    if github_env_path is not None:
        with github_env_path.open("a", encoding="utf-8", newline="\n") as handle:
            handle.write(f"PETIT_ORT_LIB={ort_lib}\n")
            handle.write(f"LD_LIBRARY_PATH={new_ld}\n")
    return str(ort_lib), new_ld


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="探测 Linux ONNX Runtime 共享库并导出 PETIT_ORT_LIB")
    parser.add_argument("--capi-dir", type=Path, default=None, help="显式指定 onnxruntime/capi 目录（供离线单测使用）")
    parser.add_argument("--github-env", type=Path, default=None, help="覆盖 GITHUB_ENV 写入路径（默认取环境变量 GITHUB_ENV）")
    args = parser.parse_args(argv)

    if args.capi_dir is not None:
        capi_dir = args.capi_dir
    else:
        import onnxruntime  # 延迟导入，便于离线测试纯路径探测函数

        capi_dir = Path(onnxruntime.__file__).resolve().parent / "capi"

    try:
        ort_lib = resolve_ort_library(capi_dir)
    except FileNotFoundError as exc:
        print(f"::error::{exc}", file=sys.stderr)
        return 1

    env_path = args.github_env
    if env_path is None and os.environ.get("GITHUB_ENV"):
        env_path = Path(os.environ["GITHUB_ENV"])

    ort_lib_str, _ = write_github_env(ort_lib, env_path, os.environ.get("LD_LIBRARY_PATH", ""))
    print(f"[OK] PETIT_ORT_LIB={ort_lib_str}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
