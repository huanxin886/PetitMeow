#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Host C++ ASan/UBSan 门禁契约与 setup_host_ort_env.py 离线单测。"""
from __future__ import annotations

import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

SCRIPTS_DIR = Path(__file__).resolve().parent
REPO_ROOT = SCRIPTS_DIR.parent
if str(SCRIPTS_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPTS_DIR))

import setup_host_ort_env  # noqa: E402


class HostSanitizerGateTests(unittest.TestCase):
    """验证 CMake、build-agent.ps1、CI workflow 与 ORT 环境探测的 Sanitizer 门禁契约。"""

    def test_cmake_and_ci_sanitizer_contracts(self) -> None:
        cmake_text = (REPO_ROOT / "agent" / "CMakeLists.txt").read_text(encoding="utf-8")
        build_yml = (REPO_ROOT / ".github" / "workflows" / "_build-and-check.yml").read_text(encoding="utf-8")
        pr_yml = (REPO_ROOT / ".github" / "workflows" / "pr-check.yml").read_text(encoding="utf-8")
        ci_yml = (REPO_ROOT / ".github" / "workflows" / "ci.yml").read_text(encoding="utf-8")

        # 1) CMakeLists.txt 选项与编译/链接标志 + 平台拦截
        self.assertIn("option(PETIT_ENABLE_SANITIZERS", cmake_text)
        self.assertIn("if (ANDROID OR MSVC OR MINGW)", cmake_text)
        self.assertIn("-fsanitize=address,undefined", cmake_text)
        self.assertIn("-fno-omit-frame-pointer", cmake_text)
        self.assertIn("-fno-sanitize-recover=undefined", cmake_text)
        self.assertIn("add_link_options(-fsanitize=address,undefined)", cmake_text)

        # 2) _build-and-check.yml 独立并行 Job 与复用的 setup_host_ort_env.py
        self.assertIn("run_sanitizers:", build_yml)
        self.assertIn("host-sanitizers:", build_yml)
        self.assertIn("build-agent.ps1 -HostOnly -Sanitizers -BuildType RelWithDebInfo", build_yml)
        self.assertEqual(build_yml.count("python3 scripts/setup_host_ort_env.py"), 2)

        # 3) PR 检查默认开启 ASan/UBSan，CI 支持按需勾选
        self.assertIn("run_sanitizers: true", pr_yml)
        self.assertIn("run_sanitizers:", ci_yml)

        # 4) 新增脚本 UTF-8 无 BOM
        for rel in (
            "scripts/setup_host_ort_env.py",
            "scripts/test_sanitizer_gate.py",
            ".github/workflows/_build-and-check.yml",
            ".github/workflows/pr-check.yml",
            ".github/workflows/ci.yml",
        ):
            self.assertFalse((REPO_ROOT / rel).read_bytes().startswith(b"\xef\xbb\xbf"), msg=rel)

    def test_build_agent_sanitizers_parameter_and_platform_guards(self) -> None:
        pwsh = shutil.which("pwsh")
        if not pwsh:
            self.skipTest("pwsh 不可用")
        script = str(REPO_ROOT / "scripts" / "build-agent.ps1")

        # 1) -Sanitizers 与 -AndroidOnly 冲突必须拒收
        p_android = subprocess.run(
            [pwsh, "-NoProfile", "-File", script, "-AndroidOnly", "-Sanitizers"],
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            check=False,
        )
        self.assertNotEqual(p_android.returncode, 0)
        self.assertIn("AndroidOnly", p_android.stderr + p_android.stdout)

        # 2) 省略 -HostOnly 必须拒收
        p_missing_host = subprocess.run(
            [pwsh, "-NoProfile", "-File", script, "-Sanitizers"],
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            check=False,
        )
        self.assertNotEqual(p_missing_host.returncode, 0)
        self.assertIn("HostOnly", p_missing_host.stderr + p_missing_host.stdout)

        # 3) Windows MinGW 宿主机必须明确拦截并提示在 Linux/CI 运行
        if os.name == "nt":
            p_win = subprocess.run(
                [pwsh, "-NoProfile", "-File", script, "-HostOnly", "-Sanitizers"],
                capture_output=True,
                text=True,
                encoding="utf-8",
                errors="replace",
                check=False,
            )
            self.assertNotEqual(p_win.returncode, 0)
            self.assertIn("libasan", p_win.stderr + p_win.stdout)

    def test_cmake_rejects_sanitizers_on_windows_mingw(self) -> None:
        if os.name != "nt":
            self.skipTest("仅在 Windows 宿主机验证 MinGW/MSVC 平台拦截")
        cmake = shutil.which("cmake")
        ninja = shutil.which("ninja")
        if not cmake or not ninja:
            self.skipTest("cmake 或 ninja 不可用")
        with tempfile.TemporaryDirectory(prefix="petit-cmake-asan-guard-") as tmp:
            proc = subprocess.run(
                [
                    cmake,
                    "-S",
                    str(REPO_ROOT / "agent"),
                    "-B",
                    tmp,
                    "-G",
                    "Ninja",
                    "-DPETIT_ENABLE_SANITIZERS=ON",
                    "-DPETIT_BUILD_AGENT_BIN=OFF",
                    "-DPETIT_BUILD_TESTS=ON",
                ],
                capture_output=True,
                text=True,
                encoding="utf-8",
                errors="replace",
                check=False,
            )
            self.assertNotEqual(proc.returncode, 0)
            self.assertIn("PETIT_ENABLE_SANITIZERS", proc.stderr + proc.stdout)

    def test_setup_host_ort_env_skips_providers_and_writes_github_env(self) -> None:
        with tempfile.TemporaryDirectory(prefix="petit-ort-env-") as tmp:
            tmp_path = Path(tmp)
            capi = tmp_path / "capi"
            capi.mkdir()
            (capi / "libonnxruntime_providers_shared.so").write_bytes(b"providers")
            main_lib = capi / "libonnxruntime.so.1.19.2"
            main_lib.write_bytes(b"ort")
            env_file = tmp_path / "github_env.txt"

            rc = setup_host_ort_env.main(["--capi-dir", str(capi), "--github-env", str(env_file)])
            self.assertEqual(rc, 0)
            written = env_file.read_text(encoding="utf-8")
            self.assertIn(f"PETIT_ORT_LIB={main_lib.resolve()}", written)
            self.assertIn(f"LD_LIBRARY_PATH={main_lib.resolve().parent}", written)

            # 仅有 providers 库时必须返回非零错误码
            main_lib.unlink()
            rc_fail = setup_host_ort_env.main(["--capi-dir", str(capi), "--github-env", str(env_file)])
            self.assertEqual(rc_fail, 1)


if __name__ == "__main__":
    unittest.main(verbosity=2)
