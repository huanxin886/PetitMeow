#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""scripts/inject_telemetry_dsn.py 单元测试（验证合法注入、非法拦截、零密钥回显与无 BOM UTF-8）。"""
from __future__ import annotations

import json
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

SCRIPTS_DIR = Path(__file__).resolve().parent
INJECT_SCRIPT = SCRIPTS_DIR / "inject_telemetry_dsn.py"
FAKE_PMK_KEY = "pmk_0123456789abcdef0123456789abcdef"
FAKE_HEX_KEY = "0123456789abcdef0123456789abcdef"


def _sample_interface(version: str = "0.3.7-beta.3") -> dict[str, object]:
    return {
        "interface_version": 2,
        "name": "PetitMeow",
        "version": version,
        "telemetry": {
            "sentry": {
                "dsn": "",
                "tracing": False,
                "traces_sample_rate": "0.0",
                "failure_attachments_sample_rate": "0.0",
                "environment": "production",
            }
        },
        "welcome": ["## 欢迎使用\n测试"],
    }


class InjectTelemetryDsnTests(unittest.TestCase):
    def _run_inject(
        self,
        interface_path: Path,
        *,
        dsn: str,
        env_name: str,
    ) -> subprocess.CompletedProcess[str]:
        env = os.environ.copy()
        env["TARGET_DSN"] = dsn
        env["TARGET_ENV"] = env_name
        return subprocess.run(
            [sys.executable, str(INJECT_SCRIPT), "--interface", str(interface_path)],
            env=env,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=15,
        )

    def test_injects_pmk_and_hex_dsn_without_bom_or_key_echo(self) -> None:
        cases = [
            (f"https://{FAKE_PMK_KEY}@telemetry.petitmeow.cn/1", "beta", FAKE_PMK_KEY),
            (f"https://{FAKE_HEX_KEY}@telemetry.petitmeow.cn/1", "production", FAKE_HEX_KEY),
        ]
        for dsn, env_name, raw_key in cases:
            with self.subTest(env_name=env_name), tempfile.TemporaryDirectory() as td:
                path = Path(td) / "interface.json"
                path.write_text(
                    json.dumps(_sample_interface("0.3.7-beta.3"), ensure_ascii=False, indent=2) + "\n",
                    encoding="utf-8",
                    newline="\n",
                )
                proc = self._run_inject(path, dsn=dsn, env_name=env_name)
                self.assertEqual(proc.returncode, 0, msg=proc.stderr + proc.stdout)
                # 严禁在日志输出回显密钥或完整 DSN
                self.assertNotIn(raw_key, proc.stdout)
                self.assertNotIn(raw_key, proc.stderr)
                self.assertNotIn(dsn, proc.stdout)
                self.assertNotIn(dsn, proc.stderr)

                raw_bytes = path.read_bytes()
                self.assertFalse(raw_bytes.startswith(b"\xef\xbb\xbf"), "Output must be UTF-8 without BOM")
                parsed = json.loads(raw_bytes.decode("utf-8"))
                self.assertEqual(parsed["version"], "0.3.7-beta.3")
                sentry = parsed["telemetry"]["sentry"]
                self.assertEqual(sentry["dsn"], dsn)
                self.assertEqual(sentry["environment"], env_name)
                self.assertFalse(sentry["tracing"])
                self.assertEqual(sentry["traces_sample_rate"], "0.0")
                self.assertEqual(sentry["failure_attachments_sample_rate"], "0.0")

    def test_rejects_invalid_dsn_and_env_without_echoing_secret_or_mutating_file(self) -> None:
        invalid_cases = [
            (f"http://{FAKE_PMK_KEY}@telemetry.petitmeow.cn/1", "production"),
            (f"https://{FAKE_PMK_KEY}@127.0.0.1/1", "production"),
            (f"https://{FAKE_PMK_KEY}@localhost/1", "production"),
            (f"https://{FAKE_PMK_KEY}@192.168.1.10/1", "production"),
            (f"https://{FAKE_PMK_KEY}@evil.example.invalid/1", "production"),
            (f"https://{FAKE_PMK_KEY}@telemetry.petitmeow.cn/1?x=1", "production"),
            ("https://badprefix_0123456789abcdef0123456789abcdef@telemetry.petitmeow.cn/1", "production"),
            ("https://ABCDEF01@telemetry.petitmeow.cn/1", "production"),
            ("", "production"),
            (f"https://{FAKE_PMK_KEY}@telemetry.petitmeow.cn/1", "staging"),
        ]
        for bad_dsn, bad_env in invalid_cases:
            with self.subTest(dsn=bad_dsn, env=bad_env), tempfile.TemporaryDirectory() as td:
                path = Path(td) / "interface.json"
                original_text = json.dumps(_sample_interface(), ensure_ascii=False, indent=2) + "\n"
                path.write_text(original_text, encoding="utf-8", newline="\n")

                proc = self._run_inject(path, dsn=bad_dsn, env_name=bad_env)
                self.assertNotEqual(proc.returncode, 0, msg=f"Expected failure for {bad_dsn} / {bad_env}")
                self.assertNotIn(FAKE_PMK_KEY, proc.stdout)
                self.assertNotIn(FAKE_PMK_KEY, proc.stderr)
                self.assertEqual(path.read_text(encoding="utf-8"), original_text)


if __name__ == "__main__":
    unittest.main()
