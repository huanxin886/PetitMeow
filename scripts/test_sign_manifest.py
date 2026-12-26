#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""热更新清单 Ed25519 签名脚本、打包脚本与 CI 契约回归单测。"""
from __future__ import annotations

import base64
import importlib.util
import json
import os
import secrets
import shutil
import subprocess
import sys
import tempfile
import unittest
import zipfile
from pathlib import Path

SCRIPTS_DIR = Path(__file__).resolve().parent
REPO_ROOT = SCRIPTS_DIR.parent
SIGN_SCRIPT = SCRIPTS_DIR / "sign_manifest.py"
PWSH_BIN = shutil.which("pwsh")

# RFC 8032 Section 7.1 TEST 1 公开标准测试私钥（仅用于测试跨语言签名确定性，绝非生产密钥）
RFC8032_TEST1_SEED_HEX = "9d61b19deffd5a60ba844af492ec2cc44449c5697b326919703bac031cae7f60"
RFC8032_TEST1_PUB_B64 = "11qYAYKxCrfVS/7TyWQHOg7hcvPapiMlrwIaaPcHURo="
# 与 core/.../Ed25519VerifierTest.kt 共享的跨语言黄金签名常量
GOLDEN_HOTFIX_SIG_B64 = "odnWdle5wOd/vWlA3d/bSO9QspMhizwtY6o6BFujBGLx7/i5df1QbS3qVj9UXGWXseg9di81WMS4CVbnB+djBA=="
GOLDEN_MODEL_SIG_B64 = "dUVsDPHVQlHb7NpaHKeThetF4nc3e9EGKVFb0k7FSxVY+6GcGO/LCu7Q4c1NWacYiJzKNF71Aa7zbzZRHZ94Bw=="


def _load_sign_module():
    spec = importlib.util.spec_from_file_location("sign_manifest", SIGN_SCRIPT)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def _run_sign_cli(args: list[str], env: dict[str, str] | None = None) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [sys.executable, str(SIGN_SCRIPT), *args],
        cwd=str(REPO_ROOT),
        env=env,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=30,
    )


class SignManifestAndWorkflowGuardTests(unittest.TestCase):
    """覆盖 sign_manifest.py、跨语言黄金向量、build-resource-pack.ps1 签名打包与 CI 密钥契约。"""

    def test_sign_manifest_hygiene_and_line_budget(self) -> None:
        raw = SIGN_SCRIPT.read_bytes()
        self.assertFalse(raw.startswith(b"\xef\xbb\xbf"), "UTF-8 BOM detected in sign_manifest.py")
        lines = raw.decode("utf-8").splitlines()
        self.assertLessEqual(len(lines), 260, f"sign_manifest.py exceeded 260-line limit: {len(lines)}")

    def test_dynamic_ed25519_sign_verify_tamper_and_zero_secret_echo(self) -> None:
        mod = _load_sign_module()
        seed = secrets.token_bytes(32)
        seed_hex = seed.hex()
        seed_b64 = base64.b64encode(seed).decode("ascii")
        pem_text = mod._private_key_pem(seed).decode("ascii")
        expected_pub_b64 = base64.b64encode(mod.derive_public_key(seed)).decode("ascii")

        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            pem_file = root / "ephemeral.pem"
            pem_file.write_text(pem_text, encoding="utf-8", newline="\n")

            # 1) --print-public-key（文件 PEM 与环境变量 raw seed 双模式）均零私钥回显
            p_pub_file = _run_sign_cli(["--print-public-key", "--private-key-file", str(pem_file)])
            self.assertEqual(p_pub_file.returncode, 0, msg=p_pub_file.stderr)
            self.assertEqual(p_pub_file.stdout.strip(), expected_pub_b64)
            self.assertNotIn("PRIVATE KEY", p_pub_file.stdout + p_pub_file.stderr)

            env_seed = dict(os.environ, EPHEMERAL_TEST_KEY=seed_b64)
            p_pub_env = _run_sign_cli(["--print-public-key", "--private-key-env", "EPHEMERAL_TEST_KEY"], env=env_seed)
            self.assertEqual(p_pub_env.returncode, 0, msg=p_pub_env.stderr)
            self.assertEqual(p_pub_env.stdout.strip(), expected_pub_b64)
            self.assertNotIn(seed_b64, p_pub_env.stdout + p_pub_env.stderr)
            self.assertNotIn(seed_hex, p_pub_env.stdout + p_pub_env.stderr)

            # 2) hotfix.json 签名、验签通过、篡改任意字段/sha256 验签失败
            hf_path = root / "hotfix.json"
            hf_doc = {
                "schema_version": 1,
                "hotfix_version": "0.3.12-test.1",
                "min_agent_abi_rev": 2026122208,
                "required_custom_actions": ["PetitStartGame"],
                "required_custom_recognitions": [],
                "files": [{"path": "interface.json", "size": 64, "sha256": "aa" * 32}],
            }
            hf_path.write_text(json.dumps(hf_doc, indent=2) + "\n", encoding="utf-8", newline="\n")

            p_sign_hf = _run_sign_cli(["--kind", "hotfix", "--manifest", str(hf_path), "--key-id", "k2026", "--private-key-file", str(pem_file)])
            self.assertEqual(p_sign_hf.returncode, 0, msg=p_sign_hf.stderr)
            self.assertNotIn("PRIVATE KEY", p_sign_hf.stdout + p_sign_hf.stderr)
            self.assertNotIn(seed_hex, p_sign_hf.stdout + p_sign_hf.stderr)
            self.assertFalse(hf_path.read_bytes().startswith(b"\xef\xbb\xbf"))

            p_ver_hf = _run_sign_cli(["--verify", "--kind", "hotfix", "--manifest", str(hf_path), "--public-key", expected_pub_b64])
            self.assertEqual(p_ver_hf.returncode, 0, msg=p_ver_hf.stderr + p_ver_hf.stdout)

            # 篡改 sha256 或 hotfix_version 必须失败
            for mutate in (
                lambda d: d["files"][0].update({"sha256": "bb" * 32}),
                lambda d: d.update({"hotfix_version": "0.3.99"}),
                lambda d: d.update({"min_agent_abi_rev": 1}),
            ):
                tampered = json.loads(hf_path.read_text(encoding="utf-8"))
                mutate(tampered)
                t_path = root / "tampered_hf.json"
                t_path.write_text(json.dumps(tampered, indent=2) + "\n", encoding="utf-8")
                p_bad = _run_sign_cli(["--verify", "--kind", "hotfix", "--manifest", str(t_path), "--public-key", expected_pub_b64])
                self.assertNotEqual(p_bad.returncode, 0)

            # 3) model-pack.json 签名、CDN 改写 url 仍验签通过、篡改 sha256/size 验签失败
            mdl_path = root / "model-pack.json"
            mdl_doc = {
                "schema_version": 1,
                "version": "0.3.12",
                "min_agent_abi_rev": 2026122208,
                "scope": "fishing",
                "models": [
                    {
                        "id": "reticle_cls_int8",
                        "role": "reticle_classifier_int8",
                        "group": "fishing",
                        "path": "model/coastal/reticle_cls_int8.onnx",
                        "precision": "int8",
                        "version": "0.3.12",
                        "size": 512,
                        "sha256": "cc" * 32,
                        "min_agent_abi_rev": 2026122208,
                        "asset_name": "petitmeow-model-reticle_cls_int8-v0.3.12.onnx",
                    }
                ],
            }
            mdl_path.write_text(json.dumps(mdl_doc, indent=2) + "\n", encoding="utf-8", newline="\n")
            p_sign_mdl = _run_sign_cli(
                ["--kind", "model", "--manifest", str(mdl_path), "--key-id", "k2026", "--private-key-env", "EPHEMERAL_TEST_KEY"],
                env=env_seed,
            )
            self.assertEqual(p_sign_mdl.returncode, 0, msg=p_sign_mdl.stderr)
            self.assertNotIn(seed_b64, p_sign_mdl.stdout + p_sign_mdl.stderr)

            # 改写 url 不应破坏签名
            rewritten = json.loads(mdl_path.read_text(encoding="utf-8"))
            rewritten["models"][0]["url"] = "https://cdn.example.invalid/reticle.onnx"
            mdl_path.write_text(json.dumps(rewritten, indent=2) + "\n", encoding="utf-8")
            self.assertEqual(
                _run_sign_cli(["--verify", "--kind", "model", "--manifest", str(mdl_path), "--public-key", expected_pub_b64]).returncode,
                0,
            )

            # 篡改 sha256 必须失败
            rewritten["models"][0]["sha256"] = "dd" * 32
            mdl_path.write_text(json.dumps(rewritten, indent=2) + "\n", encoding="utf-8")
            self.assertNotEqual(
                _run_sign_cli(["--verify", "--kind", "model", "--manifest", str(mdl_path), "--public-key", expected_pub_b64]).returncode,
                0,
            )

            # 4) 错误私钥报错同样严禁回显私钥内容
            secret_sentinel = "SECRET_PRIVATE_VALUE_MUST_NOT_LEAK_12345"
            p_err = _run_sign_cli(
                ["--print-public-key", "--private-key-env", "BAD_KEY_ENV"],
                env=dict(os.environ, BAD_KEY_ENV=secret_sentinel),
            )
            self.assertNotEqual(p_err.returncode, 0)
            self.assertNotIn(secret_sentinel, p_err.stdout + p_err.stderr)

    def test_rfc8032_test1_cross_language_golden_signatures_and_dual_backends(self) -> None:
        mod = _load_sign_module()
        hotfix_sample = {
            "schema_version": 1,
            "hotfix_version": "0.3.12-beta.1",
            "min_agent_abi_rev": 2026122208,
            "required_custom_actions": ["PetitStartGame", "PetitAutoReel"],
            "required_custom_recognitions": ["PetitSafeClaimButtonReco"],
            "files": [
                {"path": "resource/pipeline/main.json", "size": 42, "sha256": "AA" * 32},
                {"path": "interface.json", "size": 128, "sha256": "bb" * 32},
            ],
        }
        model_sample = {
            "schema_version": 1,
            "version": "0.3.12",
            "min_agent_abi_rev": 2026122208,
            "scope": "fishing",
            "models": [
                {
                    "id": "reticle_cls_int8",
                    "role": "reticle_classifier_int8",
                    "group": "fishing",
                    "path": "model/coastal/reticle_cls_int8.onnx",
                    "precision": "int8",
                    "version": "0.3.12",
                    "size": 1024,
                    "sha256": "CC" * 32,
                    "min_agent_abi_rev": 2026122208,
                    "asset_name": "petitmeow-model-reticle_cls_int8-v0.3.12.onnx",
                    "url": "https://mirror.example.com/a.onnx",
                },
                {
                    "id": "coastal_seg_int8",
                    "role": "coastal_pier_segmenter_int8",
                    "group": "fishing",
                    "path": "model/coastal/coastal_seg_int8.onnx",
                    "precision": "int8",
                    "version": "0.3.12",
                    "size": 2048,
                    "sha256": "dd" * 32,
                    "min_agent_abi_rev": 2026122208,
                    "asset_name": None,
                },
            ],
        }

        with tempfile.TemporaryDirectory() as td:
            hf_file = Path(td) / "hotfix.json"
            mdl_file = Path(td) / "model-pack.json"
            hf_file.write_text(json.dumps(hotfix_sample, indent=2) + "\n", encoding="utf-8")
            mdl_file.write_text(json.dumps(model_sample, indent=2) + "\n", encoding="utf-8")
            env = dict(os.environ, TEST1_KEY=RFC8032_TEST1_SEED_HEX)

            self.assertEqual(
                _run_sign_cli(["--kind", "hotfix", "--manifest", str(hf_file), "--key-id", "v1", "--private-key-env", "TEST1_KEY"], env=env).returncode,
                0,
            )
            self.assertEqual(
                _run_sign_cli(["--kind", "model", "--manifest", str(mdl_file), "--key-id", "v1", "--private-key-env", "TEST1_KEY"], env=env).returncode,
                0,
            )
            hf_signed = json.loads(hf_file.read_text(encoding="utf-8"))
            mdl_signed = json.loads(mdl_file.read_text(encoding="utf-8"))
            self.assertEqual(hf_signed["signature"]["value"], GOLDEN_HOTFIX_SIG_B64)
            self.assertEqual(mdl_signed["signature"]["value"], GOLDEN_MODEL_SIG_B64)

        # 若系统同时具备 openssl，额外验证 openssl 回退后端（含 PEM 私钥、model 清单与篡改返回 False）
        if shutil.which("openssl"):
            raw_seed = RFC8032_TEST1_SEED_HEX.encode("ascii")
            pem_key = mod._private_key_pem(raw_seed)
            pub_raw = base64.b64decode(RFC8032_TEST1_PUB_B64)
            self.assertEqual(base64.b64encode(mod.derive_public_key(pem_key, backend="openssl")).decode("ascii"), RFC8032_TEST1_PUB_B64)
            hf_payload = mod.build_canonical_payload("hotfix", hotfix_sample)
            mdl_payload = mod.build_canonical_payload("model", model_sample)
            self.assertEqual(base64.b64encode(mod.sign_bytes(pem_key, hf_payload, backend="openssl")).decode("ascii"), GOLDEN_HOTFIX_SIG_B64)
            self.assertEqual(base64.b64encode(mod.sign_bytes(pem_key, mdl_payload, backend="openssl")).decode("ascii"), GOLDEN_MODEL_SIG_B64)
            self.assertTrue(mod.verify_bytes(pub_raw, hf_payload, base64.b64decode(GOLDEN_HOTFIX_SIG_B64), backend="openssl"))
            self.assertTrue(mod.verify_bytes(pub_raw, mdl_payload, base64.b64decode(GOLDEN_MODEL_SIG_B64), backend="openssl"))
            # 篡改负载后 openssl 验签必须明确返回 False
            self.assertFalse(mod.verify_bytes(pub_raw, mdl_payload + b"x", base64.b64decode(GOLDEN_MODEL_SIG_B64), backend="openssl"))

    def test_canonical_payload_injectivity_rejects_comma_blank_duplicates_and_null_required_fields(self) -> None:
        mod = _load_sign_module()
        base_hf = {
            "schema_version": 1,
            "hotfix_version": "0.3.12",
            "min_agent_abi_rev": 1,
            "required_custom_actions": [],
            "required_custom_recognitions": [],
            "files": [{"path": "a.json", "size": 1, "sha256": "aa" * 32}],
        }
        with self.assertRaises(ValueError):
            mod.build_canonical_payload("hotfix", {**base_hf, "required_custom_actions": ["A,B"]})
        with self.assertRaises(ValueError):
            mod.build_canonical_payload("hotfix", {**base_hf, "required_custom_recognitions": ["  "]})
        with self.assertRaises(ValueError):
            mod.build_canonical_payload(
                "hotfix",
                {**base_hf, "files": [{"path": "a.json", "size": 1, "sha256": "aa" * 32}, {"path": "a.json", "size": 2, "sha256": "bb" * 32}]},
            )
        # 显式 JSON null 可选字段必须归一为空串，不得变成字面量 "None"
        mdl_null = {
            "schema_version": 1,
            "version": "0.3.12",
            "min_agent_abi_rev": 1,
            "scope": None,
            "models": [{"id": None, "role": None, "group": None, "path": "model/a.onnx", "precision": None, "version": None, "size": 10, "sha256": "aa" * 32, "asset_name": None}],
        }
        mdl_empty = {
            "schema_version": 1,
            "version": "0.3.12",
            "min_agent_abi_rev": 1,
            "scope": "",
            "models": [{"id": "", "role": "", "group": "", "path": "model/a.onnx", "precision": "", "version": "", "size": 10, "sha256": "aa" * 32, "asset_name": ""}],
        }
        self.assertEqual(mod.build_canonical_payload("model", mdl_null), mod.build_canonical_payload("model", mdl_empty))
        self.assertNotIn(b"None", mod.build_canonical_payload("model", mdl_null))
        with self.assertRaises(ValueError):
            mod.build_canonical_payload("model", {**mdl_empty, "models": [mdl_empty["models"][0], mdl_empty["models"][0]]})

    def test_build_resource_pack_signs_hotfix_and_model_pack_when_key_configured(self) -> None:
        if not PWSH_BIN:
            self.skipTest("pwsh not available")
        mod = _load_sign_module()
        seed = secrets.token_bytes(32)
        seed_b64 = base64.b64encode(seed).decode("ascii")
        pub_b64 = base64.b64encode(mod.derive_public_key(seed)).decode("ascii")

        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            key_file = root / "test-ed25519.key"
            key_file.write_text(seed_b64 + "\n", encoding="utf-8", newline="\n")

            # 1) -Hotfix 使用 -Ed25519PrivateKeyPath 签名
            hf_out = root / "hf_out"
            p_hf = subprocess.run(
                [
                    PWSH_BIN, "-NoProfile", "-File", str(SCRIPTS_DIR / "build-resource-pack.ps1"),
                    "-Hotfix", "-HotfixVersion", "0.3.11-beta.1+sig1",
                    "-Ed25519PrivateKeyPath", str(key_file), "-Ed25519KeyId", "ci-v1",
                    "-OutDir", str(hf_out),
                ],
                cwd=str(REPO_ROOT), capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=60,
            )
            self.assertEqual(p_hf.returncode, 0, msg=p_hf.stderr + p_hf.stdout)
            self.assertNotIn(seed_b64, p_hf.stdout + p_hf.stderr)
            hf_zip = next(hf_out.glob("petitmeow-hotfix-*.zip"))
            with zipfile.ZipFile(hf_zip) as zf:
                extracted_hf = root / "extracted-hotfix.json"
                extracted_hf.write_bytes(zf.read("hotfix.json"))
            hf_obj = json.loads(extracted_hf.read_text(encoding="utf-8"))
            self.assertEqual(hf_obj["signature"]["key_id"], "ci-v1")
            self.assertEqual(
                _run_sign_cli(["--verify", "--kind", "hotfix", "--manifest", str(extracted_hf), "--public-key", pub_b64]).returncode,
                0,
            )

            # 2) -ModelHotfix 使用环境变量 PETIT_HOTFIX_ED25519_PRIVATE_KEY + PETIT_HOTFIX_ED25519_KEY_ID 透传签名，且外置清单与包内 model-pack.json 逐字节一致
            mdl_out = root / "mdl_out"
            env_mdl = dict(os.environ, PETIT_HOTFIX_ED25519_PRIVATE_KEY=seed_b64, PETIT_HOTFIX_ED25519_KEY_ID="rot-v2")
            p_mdl = subprocess.run(
                [
                    PWSH_BIN, "-NoProfile", "-File", str(SCRIPTS_DIR / "build-resource-pack.ps1"),
                    "-ModelHotfix", "-ModelIds", "coastal_seg_int8",
                    "-HotfixVersion", "0.3.11-beta.1+sigm1", "-OutDir", str(mdl_out),
                ],
                cwd=str(REPO_ROOT), env=env_mdl, capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=60,
            )
            self.assertEqual(p_mdl.returncode, 0, msg=p_mdl.stderr + p_mdl.stdout)
            self.assertNotIn(seed_b64, p_mdl.stdout + p_mdl.stderr)
            ext_manifest = next(mdl_out.glob("petitmeow-models-manifest-*.json"))
            mdl_zip = next(mdl_out.glob("petitmeow-model-pack-*.zip"))
            with zipfile.ZipFile(mdl_zip) as zf:
                zip_manifest_bytes = zf.read("model-pack.json")
            self.assertEqual(ext_manifest.read_bytes(), zip_manifest_bytes)
            self.assertEqual(json.loads(ext_manifest.read_text(encoding="utf-8"))["signature"]["key_id"], "rot-v2")
            self.assertEqual(
                _run_sign_cli(["--verify", "--kind", "model", "--manifest", str(ext_manifest), "--public-key", pub_b64]).returncode,
                0,
            )

    def test_workflow_ed25519_signing_env_contracts(self) -> None:
        wf_dir = REPO_ROOT / ".github" / "workflows"
        build_yml = (wf_dir / "_build-and-check.yml").read_text(encoding="utf-8")
        hotfix_yml = (wf_dir / "hotfix-release.yml").read_text(encoding="utf-8")
        pr_yml = (wf_dir / "pr-check.yml").read_text(encoding="utf-8")

        self.assertIn("PETIT_HOTFIX_ED25519_PRIVATE_KEY:", build_yml)
        self.assertIn("PETIT_HOTFIX_ED25519_PRIVATE_KEY: ${{ secrets.PETIT_HOTFIX_ED25519_PRIVATE_KEY }}", build_yml)
        self.assertIn("PETIT_HOTFIX_ED25519_PUBLIC_KEYS: ${{ vars.PETIT_HOTFIX_ED25519_PUBLIC_KEYS }}", build_yml)
        self.assertIn("PETIT_HOTFIX_ED25519_KEY_ID: ${{ vars.PETIT_HOTFIX_ED25519_KEY_ID || 'v1' }}", build_yml)
        self.assertIn('[[ -n "${PETIT_HOTFIX_ED25519_PUBLIC_KEYS:-}" && -z "${PETIT_HOTFIX_ED25519_PRIVATE_KEY:-}" && "${ALLOW_EPHEMERAL}" != "true" ]]', build_yml)
        self.assertIn("PETIT_HOTFIX_ED25519_PRIVATE_KEY: ${{ secrets.PETIT_HOTFIX_ED25519_PRIVATE_KEY }}", hotfix_yml)
        self.assertIn("PETIT_HOTFIX_ED25519_KEY_ID: ${{ vars.PETIT_HOTFIX_ED25519_KEY_ID || 'v1' }}", hotfix_yml)
        self.assertIn('[[ -n "${PETIT_HOTFIX_ED25519_PUBLIC_KEYS:-}" && -z "${PETIT_HOTFIX_ED25519_PRIVATE_KEY:-}" ]]', hotfix_yml)
        # pr-check.yml 绝不透传 secrets: inherit 或签名私钥
        self.assertNotIn("PETIT_HOTFIX_ED25519_PRIVATE_KEY", pr_yml)
        self.assertNotRegex(pr_yml, r"^\s*secrets\s*:\s*inherit\b")


if __name__ == "__main__":
    unittest.main(verbosity=2)
