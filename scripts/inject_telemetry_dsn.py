#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""CI 构建期向 resource/interface.json 安全注入遥测 DSN 与 environment（UTF-8 无 BOM）。

安全约束：
- 仅从环境变量 TARGET_DSN 与 TARGET_ENV 读取注入值；
- 严格校验 DSN 格式（pmk_<32位小写hex> 或 16..64 位 hex，HTTPS，禁止回环/内网/查询串）；
- 绝不在标准输出、标准错误或异常信息中回显密钥或完整 DSN；
- 仅修改 telemetry.sentry.dsn 与 telemetry.sentry.environment，严禁改动 version 及其他字段。
"""
from __future__ import annotations

import argparse
import ipaddress
import json
import os
import re
import sys
from pathlib import Path

VALID_DSN_RE = re.compile(
    r"^https://(pmk_[0-9a-f]{32}|[0-9a-fA-F]{16,64})@([A-Za-z0-9._-]+)(?::(\d+))?/(\d+)$"
)
VALID_ENVS = frozenset({"production", "beta", "nightly"})
DEFAULT_TRUSTED_DOMAINS = frozenset({"petitmeow.cn", "sentry.io", "glitchtip.com"})
DEFAULT_INTERFACE_PATH = Path(__file__).resolve().parent.parent / "resource" / "interface.json"


def _is_allowed_public_host(host: str) -> bool:
    if not host or host == "localhost" or host.endswith(".localhost"):
        return False
    if host.startswith(".") or host.endswith(".") or ".." in host:
        return False
    try:
        ip = ipaddress.ip_address(host)
    except ValueError:
        return True
    return ip.is_global


def _is_trusted_host(host: str, trusted_domains: frozenset[str] = DEFAULT_TRUSTED_DOMAINS) -> bool:
    lower = host.lower()
    for domain in trusted_domains:
        d = domain.strip().lstrip(".").lower()
        if d and (lower == d or lower.endswith(f".{d}")):
            return True
    return False


def validate_dsn(dsn: str, *, trusted_domains: frozenset[str] = DEFAULT_TRUSTED_DOMAINS) -> tuple[str, str]:
    """校验 DSN 格式与域名白名单，返回脱敏后的 (host, project_id)。错误消息绝不含密钥。"""
    cleaned = dsn.strip()
    if not cleaned:
        raise ValueError("TARGET_DSN 不可为空")
    match = VALID_DSN_RE.fullmatch(cleaned)
    if not match:
        raise ValueError("TARGET_DSN 格式非法（仅允许 HTTPS pmk_<32位小写hex> 或 16..64 hex 标准 DSN）")
    host = match.group(2).lower()
    port_raw = match.group(3)
    project_id = match.group(4)
    if not _is_allowed_public_host(host):
        raise ValueError(f"TARGET_DSN 主机非法或指向回环/内网地址：{host}")
    if port_raw is not None:
        port = int(port_raw)
        if port < 1 or port > 65535:
            raise ValueError(f"TARGET_DSN 端口越界：{port}")
    if not _is_trusted_host(host, trusted_domains):
        raise ValueError(f"TARGET_DSN 主机未命中可信域名白名单：{host}")
    return host, project_id


def validate_env(env_name: str) -> str:
    cleaned = env_name.strip().lower()
    if cleaned not in VALID_ENVS:
        raise ValueError(f"TARGET_ENV 非法（仅允许 {sorted(VALID_ENVS)}）")
    return cleaned


def inject_telemetry_dsn(
    interface_path: Path,
    dsn: str,
    env_name: str,
    *,
    trusted_domains: frozenset[str] = DEFAULT_TRUSTED_DOMAINS,
) -> tuple[str, str, str]:
    """将校验通过的 DSN 与 environment 写入 interface.json（UTF-8 无 BOM）并执行写后回读自检。"""
    host, project_id = validate_dsn(dsn, trusted_domains=trusted_domains)
    normalized_env = validate_env(env_name)
    cleaned_dsn = dsn.strip()

    raw_bytes = interface_path.read_bytes()
    if raw_bytes.startswith(b"\xef\xbb\xbf"):
        raise ValueError("interface.json 存在禁止的 UTF-8 BOM")
    data = json.loads(raw_bytes.decode("utf-8"))
    if not isinstance(data, dict):
        raise ValueError("interface.json 顶层必须为 JSON 对象")

    original_version = data.get("version")
    telemetry = data.get("telemetry")
    if not isinstance(telemetry, dict) or not isinstance(telemetry.get("sentry"), dict):
        raise ValueError("interface.json 缺少 telemetry.sentry 对象")

    sentry = telemetry["sentry"]
    sentry["dsn"] = cleaned_dsn
    sentry["environment"] = normalized_env

    serialized = json.dumps(data, ensure_ascii=False, indent=2) + "\n"
    encoded = serialized.encode("utf-8")
    interface_path.write_bytes(encoded)

    # 写后回读自检：无 BOM、有效 JSON、版本未被改动、目标值一致
    verify_bytes = interface_path.read_bytes()
    if verify_bytes.startswith(b"\xef\xbb\xbf"):
        raise RuntimeError("写后校验失败：检测到 UTF-8 BOM")
    verified = json.loads(verify_bytes.decode("utf-8"))
    if verified.get("version") != original_version:
        raise RuntimeError("写后校验失败：interface.json version 发生意外变更")
    verified_sentry = verified.get("telemetry", {}).get("sentry", {})
    if verified_sentry.get("dsn") != cleaned_dsn or verified_sentry.get("environment") != normalized_env:
        raise RuntimeError("写后校验失败：注入结果与预期不一致")
    return host, project_id, normalized_env


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="安全注入遥测 DSN 至 resource/interface.json")
    parser.add_argument(
        "--interface",
        type=Path,
        default=DEFAULT_INTERFACE_PATH,
        help="目标 interface.json 路径（默认 resource/interface.json）",
    )
    args = parser.parse_args(argv)

    target_dsn = os.environ.get("TARGET_DSN", "")
    target_env = os.environ.get("TARGET_ENV", "")
    try:
        host, project_id, normalized_env = inject_telemetry_dsn(
            interface_path=args.interface,
            dsn=target_dsn,
            env_name=target_env,
        )
    except Exception as exc:
        print(f"[ERROR] 遥测 DSN 注入失败：{exc}", file=sys.stderr)
        return 1

    print(f"[OK] 已注入遥测配置：host={host} project={project_id} env={normalized_env}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
