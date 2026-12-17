#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""setup_maa_framework.py 下载完整性校验、SHA-256 精确跳过与全 ABI 原子切换单测。"""
from __future__ import annotations

import hashlib
import io
import sys
import tempfile
import unittest
import zipfile
from pathlib import Path
from unittest import mock

SCRIPTS_DIR = Path(__file__).resolve().parent
if str(SCRIPTS_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPTS_DIR))

import setup_maa_framework as mod  # noqa: E402


def _build_maa_zip(path: Path, files: dict[str, bytes]) -> str:
    path.parent.mkdir(parents=True, exist_ok=True)
    with zipfile.ZipFile(path, "w", compression=zipfile.ZIP_DEFLATED) as zf:
        for rel, payload in files.items():
            zf.writestr(rel, payload)
    return mod.compute_file_sha256(path)


def _minimal_so_entries(tag_bytes: bytes) -> dict[str, bytes]:
    return {
        "bin/libMaaFramework.so": b"MAA_FW_" + tag_bytes,
        "bin/libMaaUtils.so": b"MAA_UT_" + tag_bytes,
        "bin/libMaaControlUnit.so": b"MAA_CB_" + tag_bytes,
        "bin/libncnn.so": b"MAA_NC_" + tag_bytes,
        "bin/libMaaAndroidNativeControlUnit.so": b"MAA_CU_" + tag_bytes,
        "bin/libMaaAgentServer.so": b"MAA_AG_" + tag_bytes,
        "bin/libc++_shared.so": b"EXCLUDED_" + tag_bytes,
        "bin/libMaaIOSControlUnit.so": b"EXCLUDED_IOS_" + tag_bytes,
        "bin/libxdb_client.so": b"EXCLUDED_XDB_" + tag_bytes,
        "bin/libMaaReplayControlUnit.so": b"EXCLUDED_REP_" + tag_bytes,
        "bin/libMaaRecordControlUnit.so": b"EXCLUDED_REC_" + tag_bytes,
        "bin/libMaaAdbControlUnit.so": b"EXCLUDED_ADB_" + tag_bytes,
        "bin/libMaaToolkit.so": b"EXCLUDED_TK_" + tag_bytes,
        "bin/plugins/libDemoPlugin.so": b"PLUGIN_" + tag_bytes,
    }


class _FakeHttpResponse(io.BytesIO):
    def __init__(self, data: bytes, headers: dict[str, str] | None = None) -> None:
        super().__init__(data)
        self.headers = headers if headers is not None else {"Content-Length": str(len(data))}

    def __enter__(self) -> "_FakeHttpResponse":
        return self

    def __exit__(self, *args: object) -> None:
        self.close()


class SetupMaaFrameworkTests(unittest.TestCase):
    def test_min_version_requires_v6_0_0_stable_and_required_so(self) -> None:
        self.assertEqual(mod.MIN_VERSION, (6, 0, 0))
        self.assertFalse(mod.is_supported_version("v5.16.1"))
        self.assertFalse(mod.is_supported_version("v6.0.0-beta.1"))
        self.assertTrue(mod.is_supported_version("v6.0.0"))
        self.assertTrue(mod.is_supported_version("v6.0.1"))
        self.assertTrue({"libMaaControlUnit.so", "libncnn.so"}.issubset(mod.REQUIRED_SO))

    def test_parse_sha256_digest_and_find_android_assets(self) -> None:
        valid_hex = "a" * 64
        self.assertEqual(mod.parse_sha256_digest(f"sha256:{valid_hex.upper()}"), valid_hex)
        self.assertEqual(mod.parse_sha256_digest(valid_hex), valid_hex)
        self.assertIsNone(mod.parse_sha256_digest("sha256:short"))
        self.assertIsNone(mod.parse_sha256_digest(None))

        assets = [
            {
                "name": "MAA-android-aarch64-v5.16.1.zip",
                "browser_download_url": "https://example.invalid/arm64.zip",
                "size": 1234,
                "digest": f"sha256:{valid_hex}",
            },
            {
                "name": "MAA-android-x86_64-v5.16.1.zip",
                "browser_download_url": "https://example.invalid/x86_64.zip",
                "size": 5678,
            },
        ]
        found = mod.find_android_assets(assets)
        self.assertEqual(found["arm64-v8a"]["sha256"], valid_hex)
        self.assertIsNone(found["x86_64"]["sha256"])

    def test_unused_maa_control_units_and_toolkit_are_excluded(self) -> None:
        expected_excluded = {
            "libc++_shared.so",
            "libMaaIOSControlUnit.so",
            "libxdb_client.so",
            "libMaaReplayControlUnit.so",
            "libMaaRecordControlUnit.so",
            "libMaaAdbControlUnit.so",
            "libMaaToolkit.so",
        }
        self.assertTrue(expected_excluded.issubset(mod.EXCLUDE_SO))
        with tempfile.TemporaryDirectory() as td:
            archive = Path(td) / "MAA-android-aarch64-v5.16.1.zip"
            _build_maa_zip(archive, _minimal_so_entries(b"v5.16.1"))
            with zipfile.ZipFile(archive) as zf:
                picked, stats = mod.inspect_archive_so_entries(zf, with_plugins=False)
            self.assertEqual(stats["skipped"], len(expected_excluded))
            self.assertEqual(stats["plugins"], 1)
            for name in expected_excluded:
                self.assertNotIn(name, picked)
            for req in mod.REQUIRED_SO:
                self.assertIn(req, picked)

    def test_download_file_verifies_size_sha256_and_zip_crc_before_commit(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            good_src = root / "good.zip"
            good_sha = _build_maa_zip(good_src, _minimal_so_entries(b"v5.16.1"))
            good_bytes = good_src.read_bytes()

            dest = root / "cache" / "MAA-android-aarch64-v5.16.1.zip"

            # 1) SHA-256 匹配且 zip 完好 -> 落盘且不残留 .part
            with mock.patch("urllib.request.urlopen", return_value=_FakeHttpResponse(good_bytes)):
                actual_sha = mod.download_file(
                    "https://example.invalid/arm64.zip",
                    dest,
                    expected_size=len(good_bytes),
                    expected_sha256=good_sha,
                )
            self.assertEqual(actual_sha, good_sha)
            self.assertTrue(dest.is_file())
            self.assertEqual(list(dest.parent.glob("*.part")), [])

            # 2) SHA-256 不匹配 -> 抛 ValueError 且不覆盖目标、不残留 .part
            bad_dest = root / "cache" / "bad_sha.zip"
            with mock.patch("urllib.request.urlopen", return_value=_FakeHttpResponse(good_bytes)):
                with self.assertRaisesRegex(ValueError, "SHA-256"):
                    mod.download_file(
                        "https://example.invalid/arm64.zip",
                        bad_dest,
                        expected_size=len(good_bytes),
                        expected_sha256="f" * 64,
                    )
            self.assertFalse(bad_dest.exists())
            self.assertEqual(list(bad_dest.parent.glob("*.part")), [])

            # 3) 即使无 Content-Length 头，若实际长度与 expected_size 不一致仍必须报错
            trunc_dest = root / "cache" / "trunc.zip"
            with mock.patch(
                "urllib.request.urlopen",
                return_value=_FakeHttpResponse(good_bytes[:-10], headers={}),
            ):
                with self.assertRaisesRegex(OSError, "Release 声明大小不符"):
                    mod.download_file(
                        "https://example.invalid/arm64.zip",
                        trunc_dest,
                        expected_size=len(good_bytes),
                    )
            self.assertFalse(trunc_dest.exists())

            # 4) 损坏 zip 字节流（长度符合但不是有效 zip）-> 抛 BadZipFile 且不落盘
            corrupt_bytes = b"NOT_A_VALID_ZIP" * 10
            corrupt_dest = root / "cache" / "corrupt.zip"
            with mock.patch(
                "urllib.request.urlopen",
                return_value=_FakeHttpResponse(corrupt_bytes),
            ):
                with self.assertRaises(zipfile.BadZipFile):
                    mod.download_file(
                        "https://example.invalid/corrupt.zip",
                        corrupt_dest,
                        expected_size=len(corrupt_bytes),
                        expected_sha256=hashlib.sha256(corrupt_bytes).hexdigest(),
                    )
            self.assertFalse(corrupt_dest.exists())

    def test_deploy_uses_sha256_not_only_filename_and_size(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            z1_arm = root / ".maa-cache" / "MAA-android-aarch64-v5.16.0.zip"
            z1_x86 = root / ".maa-cache" / "MAA-android-x86_64-v5.16.0.zip"
            _build_maa_zip(z1_arm, _minimal_so_entries(b"AAAA"))
            _build_maa_zip(z1_x86, _minimal_so_entries(b"AAAA"))

            mod.deploy_all_abis(
                {"arm64-v8a": z1_arm, "x86_64": z1_x86},
                ["arm64-v8a", "x86_64"],
                root,
                version="v5.16.0",
            )
            arm_fw = root / mod.JNILIBS_DIR / "arm64-v8a" / "libMaaFramework.so"
            self.assertEqual(arm_fw.read_bytes(), b"MAA_FW_AAAA")
            for excluded_name in mod.EXCLUDE_SO:
                self.assertFalse(
                    (root / mod.JNILIBS_DIR / "arm64-v8a" / excluded_name).exists(),
                    f"排除库 {excluded_name} 不应落盘至 jniLibs",
                )
            self.assertEqual((root / mod.VERSION_FILE).read_text(encoding="utf-8").strip(), "v5.16.0")

            # 同文件名、同字节长度，但内容不同的新版（BBBB vs AAAA）不得被误跳过
            z2_arm = root / ".maa-cache" / "MAA-android-aarch64-v5.16.1.zip"
            z2_x86 = root / ".maa-cache" / "MAA-android-x86_64-v5.16.1.zip"
            _build_maa_zip(z2_arm, _minimal_so_entries(b"BBBB"))
            _build_maa_zip(z2_x86, _minimal_so_entries(b"BBBB"))
            self.assertEqual(len(b"MAA_FW_AAAA"), len(b"MAA_FW_BBBB"))

            mod.deploy_all_abis(
                {"arm64-v8a": z2_arm, "x86_64": z2_x86},
                ["arm64-v8a", "x86_64"],
                root,
                version="v5.16.1",
            )
            self.assertEqual(arm_fw.read_bytes(), b"MAA_FW_BBBB")
            self.assertEqual((root / mod.VERSION_FILE).read_text(encoding="utf-8").strip(), "v5.16.1")

            # 同内容再次部署时通过 SHA-256 命中跳过，不改动文件 mtime
            mtime_before = arm_fw.stat().st_mtime_ns
            mod.deploy_all_abis(
                {"arm64-v8a": z2_arm, "x86_64": z2_x86},
                ["arm64-v8a", "x86_64"],
                root,
                version="v5.16.1",
            )
            self.assertEqual(arm_fw.stat().st_mtime_ns, mtime_before)

    def test_stage_failure_on_second_abi_leaves_first_abi_untouched(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            old_arm = root / ".maa-cache" / "MAA-android-aarch64-v5.15.0.zip"
            old_x86 = root / ".maa-cache" / "MAA-android-x86_64-v5.15.0.zip"
            _build_maa_zip(old_arm, _minimal_so_entries(b"OLD1"))
            _build_maa_zip(old_x86, _minimal_so_entries(b"OLD1"))
            mod.deploy_all_abis(
                {"arm64-v8a": old_arm, "x86_64": old_x86},
                ["arm64-v8a", "x86_64"],
                root,
                version="v5.15.0",
            )

            # 新版 arm64-v8a 合法，但 x86_64 损坏或缺少关键库 -> arm64-v8a 与版本号都不得被半覆盖
            new_arm = root / ".maa-cache" / "MAA-android-aarch64-v5.16.1.zip"
            bad_x86 = root / ".maa-cache" / "MAA-android-x86_64-v5.16.1.zip"
            _build_maa_zip(new_arm, _minimal_so_entries(b"NEW2"))
            bad_x86.write_bytes(b"corrupt zip payload")

            with self.assertRaises(zipfile.BadZipFile):
                mod.deploy_all_abis(
                    {"arm64-v8a": new_arm, "x86_64": bad_x86},
                    ["arm64-v8a", "x86_64"],
                    root,
                    version="v5.16.1",
                )

            self.assertEqual((root / mod.JNILIBS_DIR / "arm64-v8a" / "libMaaFramework.so").read_bytes(), b"MAA_FW_OLD1")
            self.assertEqual((root / mod.JNILIBS_DIR / "x86_64" / "libMaaFramework.so").read_bytes(), b"MAA_FW_OLD1")
            self.assertEqual((root / mod.VERSION_FILE).read_text(encoding="utf-8").strip(), "v5.15.0")

            # 缺少必需 .so 同样不得修改任何已部署 ABI
            missing_req_x86 = root / ".maa-cache" / "MAA-android-x86_64-v5.16.2.zip"
            _build_maa_zip(missing_req_x86, {"bin/libMaaUtils.so": b"ONLY_ONE"})
            with self.assertRaisesRegex(ValueError, "缺少关键库"):
                mod.deploy_all_abis(
                    {"arm64-v8a": new_arm, "x86_64": missing_req_x86},
                    ["arm64-v8a", "x86_64"],
                    root,
                    version="v5.16.2",
                )
            self.assertEqual((root / mod.JNILIBS_DIR / "arm64-v8a" / "libMaaFramework.so").read_bytes(), b"MAA_FW_OLD1")
            self.assertEqual((root / mod.VERSION_FILE).read_text(encoding="utf-8").strip(), "v5.15.0")
            # 确认未残留临时 .staging-* 目录
            leftovers = [p.name for p in (root / mod.JNILIBS_DIR).iterdir() if p.name.startswith(".")]
            self.assertEqual(leftovers, [])

    def test_switch_failure_on_second_abi_rolls_back_first_abi(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            old_arm = root / ".maa-cache" / "MAA-android-aarch64-v5.15.0.zip"
            old_x86 = root / ".maa-cache" / "MAA-android-x86_64-v5.15.0.zip"
            _build_maa_zip(old_arm, _minimal_so_entries(b"OLD1"))
            _build_maa_zip(old_x86, _minimal_so_entries(b"OLD1"))
            mod.deploy_all_abis(
                {"arm64-v8a": old_arm, "x86_64": old_x86},
                ["arm64-v8a", "x86_64"],
                root,
                version="v5.15.0",
            )

            new_arm = root / ".maa-cache" / "MAA-android-aarch64-v5.16.1.zip"
            new_x86 = root / ".maa-cache" / "MAA-android-x86_64-v5.16.1.zip"
            _build_maa_zip(new_arm, _minimal_so_entries(b"NEW2"))
            _build_maa_zip(new_x86, _minimal_so_entries(b"NEW2"))

            orig_replace = Path.replace
            target_x86 = (root / mod.JNILIBS_DIR / "x86_64").resolve()

            def flaky_replace(self_path: Path, dst: Path) -> Path:
                # 模拟切换第二个 ABI（x86_64）时发生文件锁/权限错误
                if dst.resolve() == target_x86 and ".staging-" in str(self_path):
                    raise PermissionError("simulated file lock on x86_64 switch")
                return orig_replace(self_path, dst)

            with mock.patch.object(Path, "replace", flaky_replace):
                with self.assertRaises(PermissionError):
                    mod.deploy_all_abis(
                        {"arm64-v8a": new_arm, "x86_64": new_x86},
                        ["arm64-v8a", "x86_64"],
                        root,
                        version="v5.16.1",
                    )

            # 两个 ABI 都必须回滚到 OLD1，版本号保持 v5.15.0，不残留临时目录
            self.assertEqual((root / mod.JNILIBS_DIR / "arm64-v8a" / "libMaaFramework.so").read_bytes(), b"MAA_FW_OLD1")
            self.assertEqual((root / mod.JNILIBS_DIR / "x86_64" / "libMaaFramework.so").read_bytes(), b"MAA_FW_OLD1")
            self.assertEqual((root / mod.VERSION_FILE).read_text(encoding="utf-8").strip(), "v5.15.0")
            leftovers = [p.name for p in (root / mod.JNILIBS_DIR).iterdir() if p.name.startswith(".")]
            self.assertEqual(leftovers, [])


if __name__ == "__main__":
    unittest.main(verbosity=2)
