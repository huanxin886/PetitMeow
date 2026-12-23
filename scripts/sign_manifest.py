#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""热更新清单（hotfix.json / model-pack.json）Ed25519 签名、验签与公钥导出工具。

Canonical Payload 格式与 `:core` `HotfixManifestSignature.kt` 100% 逐字节一致：
- 优先使用 `cryptography`，未安装时自动回退至 `openssl pkeyutl`；
- 私钥支持 PKCS#8 PEM 与 32 字节 raw seed（Base64 / URL-safe Base64 / 64 位 Hex）；
- 严禁打印、回显或在异常消息中泄露私钥内容；临时私钥文件以 POSIX 0o600 独占创建。
"""
from __future__ import annotations

import argparse, base64, json, os, re, shutil, subprocess, sys, tempfile
from pathlib import Path
from typing import Any

DOMAIN_HOTFIX_V1 = "PETITMEOW-HOTFIX-V1"
DOMAIN_MODEL_MANIFEST_V1 = "PETITMEOW-MODEL-MANIFEST-V1"
# RFC 8410 ASN.1 DER 固定前缀，供 openssl 回退路径封装 32 字节 raw seed / 公钥
ED25519_PKCS8_DER_PREFIX = bytes.fromhex("302e020100300506032b657004220420")
ED25519_SPKI_DER_PREFIX = bytes.fromhex("302a300506032b6570032100")
_KEY_ID_RE = re.compile(r"^[A-Za-z0-9._-]+$")
_HEX_RE = re.compile(r"^[0-9a-fA-F]+$")
_B64_RE = re.compile(r"^[A-Za-z0-9+/_-]+={0,2}$")


def _clean_field(value: Any, name: str, *, allow_null: bool = False) -> str:
    if value is None:
        if allow_null:
            return ""
        raise ValueError(f"Field '{name}' must not be null")
    text = str(value)
    if "\n" in text or "\r" in text or "\t" in text:
        raise ValueError(f"Field '{name}' contains forbidden control character (LF/CR/TAB)")
    return text


def _clean_comma_item(value: Any, name: str) -> str:
    text = _clean_field(value, name)
    if not text.strip() or "," in text:
        raise ValueError(f"Field '{name}' item must be non-blank and must not contain ','")
    return text


def build_hotfix_canonical_payload(manifest: dict[str, Any]) -> bytes:
    """构造 hotfix.json 的域分离确定性 Canonical Payload（Unicode 码位序，单射无重复 path）。"""
    actions = sorted(_clean_comma_item(x, "required_custom_actions") for x in (manifest.get("required_custom_actions") or []))
    recos = sorted(_clean_comma_item(x, "required_custom_recognitions") for x in (manifest.get("required_custom_recognitions") or []))
    seen: set[str] = set()
    files: list[tuple[str, int, str]] = []
    for e in (manifest.get("files") or []):
        p = _clean_field(e.get("path"), "files.path")
        if p in seen:
            raise ValueError(f"Duplicate file path in hotfix manifest: {p}")
        seen.add(p)
        files.append((p, int(e["size"]), _clean_field(e.get("sha256"), "files.sha256").lower()))
    files.sort()
    lines = [
        DOMAIN_HOTFIX_V1, str(int(manifest["schema_version"])), _clean_field(manifest.get("hotfix_version"), "hotfix_version"),
        str(int(manifest.get("min_agent_abi_rev", 0))), ",".join(actions), ",".join(recos),
        *(f"{p}\t{sz}\t{h}" for p, sz, h in files),
    ]
    return ("\n".join(lines) + "\n").encode("utf-8")


def build_model_manifest_canonical_payload(manifest: dict[str, Any]) -> bytes:
    """构造 model-pack.json / petitmeow-models-manifest-v*.json 的 Canonical Payload（url 不入签）。"""
    seen: set[str] = set()
    rows: list[tuple[str, str, str, str, str, str, int, str, int, str]] = []
    for m in (manifest.get("models") or []):
        path = _clean_field(m.get("path"), "models.path")
        if path in seen:
            raise ValueError(f"Duplicate model path in model manifest: {path}")
        seen.add(path)
        rows.append((
            _clean_field(m.get("id"), "models.id", allow_null=True), _clean_field(m.get("role"), "models.role", allow_null=True),
            _clean_field(m.get("group"), "models.group", allow_null=True), path,
            _clean_field(m.get("precision"), "models.precision", allow_null=True), _clean_field(m.get("version"), "models.version", allow_null=True),
            int(m["size"]), _clean_field(m.get("sha256"), "models.sha256").lower(),
            int(m.get("min_agent_abi_rev", 0)), _clean_field(m.get("asset_name"), "models.asset_name", allow_null=True),
        ))
    rows.sort(key=lambda r: (r[3], r[0], r[5], r[7]))
    lines = [
        DOMAIN_MODEL_MANIFEST_V1, str(int(manifest["schema_version"])), _clean_field(manifest.get("version"), "version", allow_null=True),
        str(int(manifest.get("min_agent_abi_rev", 0))), _clean_field(manifest.get("scope"), "scope", allow_null=True),
        *("\t".join(str(x) for x in r) for r in rows),
    ]
    return ("\n".join(lines) + "\n").encode("utf-8")


def build_canonical_payload(kind: str, manifest: dict[str, Any]) -> bytes:
    if kind == "hotfix":
        return build_hotfix_canonical_payload(manifest)
    if kind == "model":
        return build_model_manifest_canonical_payload(manifest)
    raise ValueError(f"Unsupported manifest kind: {kind}")


def decode_fixed_bytes(raw: str, expected_len: int, label: str) -> bytes:
    cleaned = raw.strip()
    if len(cleaned) == expected_len * 2 and _HEX_RE.match(cleaned):
        return bytes.fromhex(cleaned)
    if not cleaned or not _B64_RE.match(cleaned):
        raise ValueError(f"Invalid {label} encoding (expected base64 or {expected_len * 2}-char hex)")
    std = cleaned.replace("-", "+").replace("_", "/")
    if len(std) % 4 == 1:
        raise ValueError(f"Invalid {label} base64 length")
    if len(std) % 4:
        std += "=" * (4 - len(std) % 4)
    try:
        data = base64.b64decode(std, validate=True)
    except Exception as exc:
        raise ValueError(f"Invalid {label} base64 payload") from exc
    if len(data) != expected_len:
        raise ValueError(f"Invalid {label} byte length: expected {expected_len}, got {len(data)}")
    return data


def _parse_private_key(raw_bytes: bytes) -> tuple[bytes | None, bytes | None]:
    if len(raw_bytes) == 32:
        return None, raw_bytes
    try:
        text = raw_bytes.decode("utf-8").strip()
    except UnicodeDecodeError as exc:
        raise ValueError("Private key is neither 32-byte raw seed nor valid UTF-8") from exc
    if not text:
        raise ValueError("Private key input is empty")
    if "BEGIN" in text and "PRIVATE KEY" in text:
        return (text.replace("\\r\\n", "\n").replace("\\n", "\n").replace("\r\n", "\n").strip() + "\n").encode("ascii"), None
    return None, decode_fixed_bytes(text, 32, "Ed25519 private seed")


def _der_to_pem(der_bytes: bytes, label: str) -> bytes:
    b64 = base64.b64encode(der_bytes).decode("ascii")
    body = "\n".join(b64[i : i + 64] for i in range(0, len(b64), 64))
    return f"-----BEGIN {label}-----\n{body}\n-----END {label}-----\n".encode("ascii")

def _private_key_pem(raw_key: bytes) -> bytes:
    pem, seed = _parse_private_key(raw_key)
    return pem if pem is not None else _der_to_pem(ED25519_PKCS8_DER_PREFIX + seed, "PRIVATE KEY")

def _write_secret_file(path: Path, data: bytes) -> None:
    """以 POSIX 0o600 独占创建临时私钥文件，消除先写后 chmod 的竞态窗口。"""
    fd = os.open(str(path), os.O_WRONLY | os.O_CREAT | os.O_EXCL | getattr(os, "O_BINARY", 0), 0o600)
    with os.fdopen(fd, "wb") as fh:
        fh.write(data)

def _use_openssl(backend: str) -> bool:
    if backend in ("openssl", "cryptography"):
        return backend == "openssl"
    try:
        from cryptography.hazmat.primitives.asymmetric import ed25519  # noqa: F401
        return False
    except ImportError:
        return True

def _load_crypto_priv(raw_key: bytes) -> Any:
    from cryptography.hazmat.primitives import serialization
    from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey
    pem, seed = _parse_private_key(raw_key)
    key = Ed25519PrivateKey.from_private_bytes(seed) if seed is not None else serialization.load_pem_private_key(pem, password=None)
    if not isinstance(key, Ed25519PrivateKey):
        raise ValueError("Loaded PEM key is not an Ed25519 private key")
    return key

def _run_openssl(args: list[str]) -> subprocess.CompletedProcess[bytes]:
    exe = shutil.which("openssl")
    if not exe:
        raise RuntimeError("Neither Python 'cryptography' nor 'openssl' binary is available")
    return subprocess.run([exe, *args], capture_output=True, check=False)

def sign_bytes(raw_key: bytes, payload: bytes, *, backend: str = "auto") -> bytes:
    if not _use_openssl(backend):
        return _load_crypto_priv(raw_key).sign(payload)
    with tempfile.TemporaryDirectory(prefix="petit_ed25519_") as td:
        kp, mp, sp = Path(td) / "k.pem", Path(td) / "m.bin", Path(td) / "s.bin"
        _write_secret_file(kp, _private_key_pem(raw_key)); mp.write_bytes(payload)
        proc = _run_openssl(["pkeyutl", "-sign", "-inkey", str(kp), "-rawin", "-in", str(mp), "-out", str(sp)])
        if proc.returncode != 0 or not sp.is_file() or len(sig := sp.read_bytes()) != 64:
            raise RuntimeError("openssl Ed25519 signing failed")
        return sig

def derive_public_key(raw_key: bytes, *, backend: str = "auto") -> bytes:
    if not _use_openssl(backend):
        from cryptography.hazmat.primitives import serialization
        return _load_crypto_priv(raw_key).public_key().public_bytes(serialization.Encoding.Raw, serialization.PublicFormat.Raw)
    with tempfile.TemporaryDirectory(prefix="petit_ed25519_") as td:
        kp = Path(td) / "k.pem"
        _write_secret_file(kp, _private_key_pem(raw_key))
        proc = _run_openssl(["pkey", "-in", str(kp), "-pubout", "-outform", "DER"])
        if proc.returncode != 0 or len(proc.stdout) != 44 or not proc.stdout.startswith(ED25519_SPKI_DER_PREFIX):
            raise RuntimeError("openssl failed to extract 32-byte Ed25519 public key")
        return proc.stdout[len(ED25519_SPKI_DER_PREFIX) :]

def verify_bytes(pub_bytes: bytes, payload: bytes, sig_bytes: bytes, *, backend: str = "auto") -> bool:
    if not _use_openssl(backend):
        from cryptography.exceptions import InvalidSignature
        from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PublicKey
        try:
            Ed25519PublicKey.from_public_bytes(pub_bytes).verify(sig_bytes, payload); return True
        except (InvalidSignature, ValueError):
            return False
    with tempfile.TemporaryDirectory(prefix="petit_ed25519_") as td:
        pp, mp, sp = Path(td) / "p.pem", Path(td) / "m.bin", Path(td) / "s.bin"
        pp.write_bytes(_der_to_pem(ED25519_SPKI_DER_PREFIX + pub_bytes, "PUBLIC KEY"))
        mp.write_bytes(payload); sp.write_bytes(sig_bytes)
        return _run_openssl(["pkeyutl", "-verify", "-pubin", "-inkey", str(pp), "-rawin", "-in", str(mp), "-sigfile", str(sp)]).returncode == 0

def _load_private_key_bytes(key_file: str | None, key_env: str | None) -> bytes:
    if bool(key_file) == bool(key_env):
        raise ValueError("Specify exactly one of --private-key-file or --private-key-env")
    if key_file:
        path = Path(key_file)
        if not path.is_file():
            raise ValueError(f"Private key file does not exist: {path}")
        return path.read_bytes()
    raw_env = os.environ.get(key_env or "", "")
    if not raw_env.strip():
        raise ValueError(f"Environment variable '{key_env}' is unset or empty")
    return raw_env.encode("utf-8")


def main(argv: list[str] | None = None) -> int:
    p = argparse.ArgumentParser(description="Sign or verify PetitMeow hotfix manifests with Ed25519")
    p.add_argument("--kind", choices=("hotfix", "model")); p.add_argument("--manifest", type=Path)
    p.add_argument("--key-id", default=""); p.add_argument("--private-key-file"); p.add_argument("--private-key-env")
    p.add_argument("--verify", action="store_true"); p.add_argument("--public-key"); p.add_argument("--print-public-key", action="store_true")
    args = p.parse_args(argv)
    try:
        if args.print_public_key:
            print(base64.b64encode(derive_public_key(_load_private_key_bytes(args.private_key_file, args.private_key_env))).decode("ascii"))
            return 0
        if not args.kind or not args.manifest or not args.manifest.is_file():
            raise ValueError("--kind and an existing --manifest file are required")
        manifest = json.loads(args.manifest.read_text(encoding="utf-8"))
        if not isinstance(manifest, dict):
            raise ValueError("Manifest JSON root must be an object")
        payload = build_canonical_payload(args.kind, manifest)
        if args.verify:
            pub_bytes = decode_fixed_bytes(args.public_key or "", 32, "Ed25519 public key")
            sig_block = manifest.get("signature")
            if not isinstance(sig_block, dict) or str(sig_block.get("alg", "")).strip().lower() != "ed25519":
                print("[FAIL] Missing or unsupported signature block", file=sys.stderr); return 1
            if not verify_bytes(pub_bytes, payload, decode_fixed_bytes(str(sig_block.get("value", "")), 64, "Ed25519 signature")):
                print("[FAIL] Ed25519 signature verification failed", file=sys.stderr); return 1
            print(f"[OK] Verified {args.kind} manifest signature (key_id={sig_block.get('key_id', '')})"); return 0
        key_id = args.key_id.strip()
        if not key_id or not _KEY_ID_RE.match(key_id):
            raise ValueError("--key-id must match ^[A-Za-z0-9._-]+$")
        sig_bytes = sign_bytes(_load_private_key_bytes(args.private_key_file, args.private_key_env), payload)
        manifest["signature"] = {"alg": "ed25519", "key_id": key_id, "value": base64.b64encode(sig_bytes).decode("ascii")}
        args.manifest.write_text(json.dumps(manifest, ensure_ascii=False, indent=2) + "\n", encoding="utf-8", newline="\n")
        print(f"[OK] Signed {args.kind} manifest: {args.manifest} (key_id={key_id})"); return 0
    except Exception as exc:
        print(f"[ERROR] {exc}", file=sys.stderr); return 1


if __name__ == "__main__":
    raise SystemExit(main())
