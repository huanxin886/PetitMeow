#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
从 GitHub Release 下载 MaaFramework 的 Android 产物，把 .so 铺进 app/src/main/jniLibs/<abi>/

用法:
    python scripts/setup_maa_framework.py                  # 取 latest release
    python scripts/setup_maa_framework.py --tag v6.0.0     # 取指定 tag
    python scripts/setup_maa_framework.py --skip-download  # 不联网，用缓存里最新的版本重新铺（可配 --tag）
    python scripts/setup_maa_framework.py --abi arm64-v8a  # 只处理一个 ABI
    python scripts/setup_maa_framework.py --force          # 内容一致也重新铺

说明:
  - release 产物是 zip（`MAA-android-<arch>-<tag>.zip`），.so 在压缩包的 bin/ 下
  - 默认排除 libc++_shared.so（使用 NDK 侧配置）及 6 个 Android 端零引用的 Maa 外围库；bin/plugins/ 示例插件默认不打包，要的话加 --with-plugins
  - 下载先写 .part，校验字节长度、GitHub Release SHA-256 digest（若有）及 zip CRC32 完整性后才落盘
  - 目标目录按逐文件 SHA-256 精确比对一致才跳过；否则将全部目标 ABI 统一解压暂存并复核 SHA-256 后，
    同卷两阶段原子切换，任意 ABI 失败时自动回滚已切换目录，绝不留下跨 ABI 半新半旧状态
  - 低于 MIN_VERSION 的 release 拒绝下载，缓存里的旧版本产物铺开时跳过
  - 代理读 http_proxy / https_proxy；只设了 ALL_PROXY 时用它补上
"""

import argparse
import hashlib
import io
import json
import os
import re
import shutil
import sys
import urllib.error
import urllib.request
import uuid
import zipfile
from pathlib import Path

# Windows 控制台编码（使用 reconfigure 避免 import 测试时破坏 sys.stdout）
if sys.platform == "win32":
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    if hasattr(sys.stderr, "reconfigure"):
        sys.stderr.reconfigure(encoding="utf-8", errors="replace")

DEFAULT_GITHUB_REPO = "MaaXYZ/MaaFramework"
API_BASE = f"https://api.github.com/repos/{DEFAULT_GITHUB_REPO}"

# release 产物名里的 arch 关键字 -> jniLibs 子目录
ABI_MAP = {
    "android-aarch64": "arm64-v8a",
    "android-x86_64": "x86_64",
}

# 排除上游 libc++_shared.so（与 NDK 配置一致）及 6 个 Android 端零引用、核心库 DT_NEEDED=0 的外围库
# （本应用仅使用 libMaaAndroidNativeControlUnit.so 与 libMaaCustomControlUnit.so，其余控制器仅按需 dlopen）
EXCLUDE_SO: set[str] = {
    "libc++_shared.so",
    "libMaaIOSControlUnit.so",
    "libxdb_client.so",
    "libMaaReplayControlUnit.so",
    "libMaaRecordControlUnit.so",
    "libMaaAdbControlUnit.so",
    "libMaaToolkit.so",
}

# 示例插件，默认不打包
PLUGIN_DIR_PART = "plugins"

JNILIBS_DIR = "app/src/main/jniLibs"
CACHE_DIR = ".maa-cache"
VERSION_FILE = ".maafwversion"

# 缺了这些库 native 侧起不来，暂存阶段即硬校验拦截
# libMaaControlUnit.so（v6.0 #1631）与 libncnn.so 是 libMaaFramework.so 的 DT_NEEDED
REQUIRED_SO = {
    "libMaaFramework.so",
    "libMaaUtils.so",
    "libMaaControlUnit.so",
    "libncnn.so",
    "libMaaAndroidNativeControlUnit.so",
}

# MAA-android-aarch64-v4.5.0.zip / MAA-android-x86_64-v4.5.0-beta.1.zip
ZIP_VERSION_RE = re.compile(r"-android-(?:aarch64|x86_64)-(v[0-9A-Za-z.\-+]+)\.zip$")
SHA256_HEX_RE = re.compile(r"^[0-9a-f]{64}$")

# 外壳支持的最低 MaaFramework 版本：停止判定靠 v6.0（#1660）的 Cancelled(6000)，更旧的会把被停任务当成失败
MIN_VERSION = (6, 0, 0)
SEMVER_RE = re.compile(r"^v?(\d+)\.(\d+)\.(\d+)(-[0-9A-Za-z.\-]+)?(\+[0-9A-Za-z.\-]+)?$")


def version_key(tag: str) -> tuple:
    """同一核心版本里正式版排在 pre-release 之后"""
    m = SEMVER_RE.match(tag)
    return tuple(int(part) for part in m.group(1, 2, 3)), m.group(4) is None, m.group(4) or ""


def min_version_text() -> str:
    return "v" + ".".join(map(str, MIN_VERSION))


def is_supported_version(tag: str) -> bool:
    """解析不出版本号的 tag 一律不认；MIN_VERSION 自己的 pre-release（如 6.0.0-beta.x）按 semver 排在它之前，也不认"""
    m = SEMVER_RE.match(tag)
    if not m:
        return False
    core = tuple(int(part) for part in m.group(1, 2, 3))
    if core != MIN_VERSION:
        return core > MIN_VERSION
    return m.group(4) is None


def get_project_root() -> Path:
    return Path(__file__).resolve().parent.parent


def parse_sha256_digest(raw: object) -> str | None:
    """解析 GitHub Release asset 的 digest 字段（如 `sha256:<64-hex>`）或裸 64 位 hex。"""
    if not isinstance(raw, str):
        return None
    text = raw.strip().lower()
    if text.startswith("sha256:"):
        text = text[len("sha256:"):].strip()
    return text if SHA256_HEX_RE.fullmatch(text) else None


def compute_file_sha256(path: Path) -> str:
    """流式计算本地文件 SHA-256 小写十六进制摘要。"""
    digest = hashlib.sha256()
    with open(path, "rb") as handle:
        while True:
            chunk = handle.read(1024 * 1024)
            if not chunk:
                break
            digest.update(chunk)
    return digest.hexdigest()


def verify_archive_integrity(
    archive: Path,
    *,
    expected_size: int | None = None,
    expected_sha256: str | None = None,
) -> tuple[bool, str]:
    """校验压缩包存在性、字节数、预期 SHA-256（若有）与 zip CRC32 完整性。"""
    if not archive.is_file():
        return False, "文件不存在"
    actual_size = archive.stat().st_size
    if expected_size is not None and actual_size != expected_size:
        return False, f"文件大小不匹配（实际 {actual_size}，期望 {expected_size}）"
    if expected_sha256:
        actual_sha = compute_file_sha256(archive)
        if actual_sha != expected_sha256.lower():
            return False, f"SHA-256 不匹配（实际 {actual_sha[:12]}...，期望 {expected_sha256[:12]}...）"
    try:
        with zipfile.ZipFile(archive) as zf:
            bad_member = zf.testzip()
            if bad_member is not None:
                return False, f"zip 内部条目 CRC32 损坏：{bad_member}"
    except (zipfile.BadZipFile, OSError, RuntimeError) as exc:
        return False, f"zip 校验失败：{exc}"
    return True, "ok"


def _request(url: str, accept: str, with_auth: bool, token: str | None):
    req = urllib.request.Request(url)
    req.add_header("Accept", accept)
    req.add_header("User-Agent", "MaaFwApp-Setup")
    if with_auth and token:
        req.add_header("Authorization", f"token {token}")
    return req


def install_proxy_opener() -> None:
    """urllib 不认 ALL_PROXY：没设 http_proxy / https_proxy 时拿它补上，socks 代理 urllib 用不了，不补"""
    proxies = urllib.request.getproxies()
    fallback = proxies.get("all")
    if fallback and fallback.lower().startswith(("http://", "https://")):
        for scheme in ("http", "https"):
            proxies.setdefault(scheme, fallback)
    urllib.request.install_opener(urllib.request.build_opener(urllib.request.ProxyHandler(proxies)))


def _print_rate_limit_hint(
    error: urllib.error.HTTPError, *, token_configured: bool
) -> None:
    """GitHub 返回限流信息时，提示用户下一步操作，并保留响应体。"""
    response_bytes = b""
    try:
        # 直接读底层流，避免 HTTPError 将旧流的 read 方法缓存到实例上。
        response_bytes = error.fp.read()
    except (OSError, AttributeError):
        pass
    finally:
        # HTTPError 是可读取的响应对象。恢复已读取的内容，避免提示逻辑吞掉诊断信息。
        if response_bytes:
            restored_response = io.BytesIO(response_bytes)
            error.fp = restored_response
            error.file = restored_response

    response = response_bytes.decode("utf-8", errors="replace")
    remaining = error.headers.get("X-RateLimit-Remaining")
    retry_after = error.headers.get("Retry-After")
    error_message = f"{error.reason}\n{response}".lower()
    if remaining != "0" and retry_after is None and "rate limit" not in error_message:
        return

    if token_configured:
        print(
            "[HINT] 已配置 GITHUB_TOKEN，但 GitHub 请求仍触发 rate limit；"
            "若此前收到 401，请更换为可访问目标仓库的 token，否则请等待限额恢复后重试"
        )
    else:
        print("[HINT] GitHub 请求已触发 rate limit，请配置环境变量 GITHUB_TOKEN 后重试")


def fetch_json(url: str) -> dict:
    token = os.environ.get("GITHUB_TOKEN")

    def _do(with_auth: bool) -> dict:
        with urllib.request.urlopen(
            _request(url, "application/vnd.github.v3+json", with_auth, token), timeout=30
        ) as resp:
            return json.loads(resp.read().decode("utf-8"))

    if not token:
        return _do(with_auth=False)
    try:
        return _do(with_auth=True)
    except urllib.error.HTTPError as e:
        # GITHUB_TOKEN 作用域限于当前仓库，访问别的公开仓库时会 401，退回匿名
        if e.code == 401:
            print(f"[WARN] 带 token 请求被拒（{e.code}），改用匿名重试")
            return _do(with_auth=False)
        raise


def download_file(
    url: str,
    dest: Path,
    *,
    expected_size: int | None = None,
    expected_sha256: str | None = None,
) -> str:
    """下载文件到 `.part`，校验长度、可选 SHA-256 及 zip CRC32 完整性后再原子改名落盘。"""
    print(f"  [DOWNLOAD] {dest.name}")
    token = os.environ.get("GITHUB_TOKEN")
    dest.parent.mkdir(parents=True, exist_ok=True)
    try:
        resp_ctx = urllib.request.urlopen(
            _request(url, "application/octet-stream", bool(token), token), timeout=600
        )
    except urllib.error.HTTPError as e:
        if e.code == 401 and token:
            print(f"[WARN] 带 token 下载被拒（{e.code}），改用匿名重试")
            try:
                resp_ctx = urllib.request.urlopen(
                    _request(url, "application/octet-stream", False, token), timeout=600
                )
            except urllib.error.HTTPError as retry_error:
                _print_rate_limit_hint(retry_error, token_configured=bool(token))
                raise
        else:
            _print_rate_limit_hint(e, token_configured=bool(token))
            raise

    part = dest.with_name(f"{dest.name}.{os.getpid()}.part")
    hasher = hashlib.sha256()
    try:
        with resp_ctx as resp:
            header_total = int(resp.headers.get("Content-Length", 0) or 0)
            progress_total = header_total or (expected_size or 0)
            downloaded = 0
            with open(part, "wb") as f:
                while True:
                    chunk = resp.read(1024 * 1024)
                    if not chunk:
                        break
                    f.write(chunk)
                    hasher.update(chunk)
                    downloaded += len(chunk)
                    if progress_total > 0:
                        pct = min(100, downloaded * 100 // progress_total)
                        print(
                            f"\r    {downloaded / (1024 * 1024):.1f}/{progress_total / (1024 * 1024):.1f} MB ({pct}%)",
                            end="",
                            flush=True,
                        )
            print()

        if header_total and downloaded != header_total:
            raise OSError(f"{dest.name} 下载不完整：{downloaded}/{header_total} 字节")
        if expected_size is not None and downloaded != expected_size:
            raise OSError(f"{dest.name} 与 Release 声明大小不符：{downloaded}/{expected_size} 字节")

        actual_sha256 = hasher.hexdigest()
        if expected_sha256 and actual_sha256 != expected_sha256.lower():
            raise ValueError(
                f"{dest.name} SHA-256 校验失败（实际 {actual_sha256}，期望 {expected_sha256.lower()}）"
            )

        if dest.suffix.lower() == ".zip":
            ok, reason = verify_archive_integrity(part, expected_size=expected_size)
            if not ok:
                raise zipfile.BadZipFile(f"{dest.name} 下载后完整性校验失败：{reason}")

        part.replace(dest)
        return actual_sha256
    except BaseException:
        part.unlink(missing_ok=True)
        raise


def get_release_assets(tag: str | None) -> tuple[str, list]:
    url = f"{API_BASE}/releases/tags/{tag}" if tag else f"{API_BASE}/releases/latest"
    print(f"[FETCH] {url}")
    try:
        data = fetch_json(url)
    except urllib.error.HTTPError as e:
        print(f"[ERROR] 请求失败: {e.code} {e.reason}")
        _print_rate_limit_hint(
            e, token_configured=bool(os.environ.get("GITHUB_TOKEN"))
        )
        sys.exit(1)
    tag_name = data.get("tag_name", "unknown")
    print(f"  tag: {tag_name}")
    return tag_name, data.get("assets", [])


def find_android_assets(assets: list) -> dict:
    result = {}
    for asset in assets:
        name = asset["name"]
        if not name.endswith(".zip"):
            continue
        for keyword, abi in ABI_MAP.items():
            if keyword in name:
                result[abi] = {
                    "name": name,
                    "url": asset["browser_download_url"],
                    "size": asset["size"],
                    "sha256": parse_sha256_digest(asset.get("digest")),
                }
    return result


def cached_archives(cache_dir: Path) -> dict[str, dict[str, Path]]:
    """缓存里支持的产物：版本 -> {abi: zip}"""
    result: dict[str, dict[str, Path]] = {}
    for archive in cache_dir.glob("MAA-android-*.zip"):
        m = ZIP_VERSION_RE.search(archive.name)
        if not m or not is_supported_version(m.group(1)):
            continue
        for keyword, abi in ABI_MAP.items():
            if keyword in archive.name:
                result.setdefault(m.group(1), {})[abi] = archive
    return result


def inspect_archive_so_entries(
    zf: zipfile.ZipFile,
    *,
    with_plugins: bool,
) -> tuple[dict[str, zipfile.ZipInfo], dict[str, int]]:
    """筛选压缩包内需要铺开的 `.so` 列表并强制校验关键库齐全。"""
    stats = {"so": 0, "skipped": 0, "plugins": 0}
    picked: dict[str, zipfile.ZipInfo] = {}
    for info in zf.infolist():
        if info.is_dir():
            continue
        parts = Path(info.filename).parts
        name = parts[-1]
        if not name.endswith(".so"):
            continue
        if name in EXCLUDE_SO:
            stats["skipped"] += 1
            continue
        if PLUGIN_DIR_PART in parts[:-1]:
            if not with_plugins:
                stats["plugins"] += 1
                continue
        # jniLibs/<abi>/ 是平铺的，同名会互相覆盖
        if name in picked:
            print(f"    [WARN] 同名 .so 冲突，后者覆盖前者: {info.filename}")
        picked[name] = info

    stats["so"] = len(picked)
    missing = REQUIRED_SO - set(picked)
    if missing:
        raise ValueError(f"压缩包缺少关键库: {', '.join(sorted(missing))}")
    return picked, stats


def _compute_zip_entry_sha256(zf: zipfile.ZipFile, info: zipfile.ZipInfo) -> str:
    digest = hashlib.sha256()
    with zf.open(info) as src:
        while True:
            chunk = src.read(1024 * 1024)
            if not chunk:
                break
            digest.update(chunk)
    return digest.hexdigest()


def dir_matches_sha256(jnilib_dir: Path, expected_hashes: dict[str, str]) -> bool:
    """仅当目标目录内文件集合精确匹配且每个 `.so` 的 SHA-256 完全一致时才返回 True。"""
    if not jnilib_dir.is_dir():
        return False
    entries = list(jnilib_dir.iterdir())
    if any(not entry.is_file() for entry in entries):
        return False
    existing_names = {entry.name for entry in entries}
    if existing_names != set(expected_hashes.keys()):
        return False
    for name, expected_sha in expected_hashes.items():
        if compute_file_sha256(jnilib_dir / name) != expected_sha:
            return False
    return True


def _atomic_write_text(path: Path, text: str) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_name(f"{path.name}.{os.getpid()}.{uuid.uuid4().hex[:8]}.tmp")
    try:
        tmp.write_text(text, encoding="utf-8", newline="\n")
        tmp.replace(path)
    except BaseException:
        tmp.unlink(missing_ok=True)
        raise


def deploy_all_abis(
    archives: dict[str, Path],
    target_abis: list[str],
    project_root: Path,
    *,
    with_plugins: bool = False,
    force: bool = False,
    version: str | None = None,
) -> dict[str, dict]:
    """全 ABI 统一校验、SHA-256 暂存后同卷整体原子切换；任意步骤失败自动回滚已切换 ABI。"""
    jnilibs_root = project_root / JNILIBS_DIR
    tx_id = f"{os.getpid()}-{uuid.uuid4().hex[:8]}"
    tx_staging = jnilibs_root / f".staging-{tx_id}"
    tx_backup = jnilibs_root / f".backup-{tx_id}"

    all_stats: dict[str, dict] = {}
    pending_abis: list[str] = []

    # Phase 1: 全 ABI 完整性校验、SHA-256 精确比对与统一暂存（零修改现有 jniLibs）
    try:
        for abi in target_abis:
            archive = archives[abi]
            with zipfile.ZipFile(archive) as zf:
                bad_member = zf.testzip()
                if bad_member is not None:
                    raise zipfile.BadZipFile(f"{archive.name} 内部条目 CRC32 损坏: {bad_member}")

                picked, stats = inspect_archive_so_entries(zf, with_plugins=with_plugins)
                expected_hashes = {
                    name: _compute_zip_entry_sha256(zf, info)
                    for name, info in picked.items()
                }
                all_stats[abi] = stats

                target_dir = jnilibs_root / abi
                if not force and dir_matches_sha256(target_dir, expected_hashes):
                    print(f"  [SKIP] {abi} 与 {archive.name} SHA-256 完全一致，不重新铺")
                    continue

                print(f"  [STAGE] {archive.name} -> {abi}")
                abi_stage = tx_staging / abi
                abi_stage.mkdir(parents=True, exist_ok=True)
                for name, info in picked.items():
                    out_path = abi_stage / name
                    with zf.open(info) as src, open(out_path, "wb") as out:
                        shutil.copyfileobj(src, out)
                    actual_sha = compute_file_sha256(out_path)
                    if actual_sha != expected_hashes[name]:
                        raise OSError(f"{abi}/{name} 暂存落盘 SHA-256 校验失败")
                pending_abis.append(abi)
    except BaseException:
        shutil.rmtree(tx_staging, ignore_errors=True)
        raise

    # Phase 2: 同卷整体原子切换（先移入备份再换入新目录），任意失败反向回滚全部已动 ABI
    if pending_abis:
        tx_backup.mkdir(parents=True, exist_ok=True)
        moved_to_backup: list[str] = []
        swapped_new: list[str] = []
        try:
            for abi in pending_abis:
                target_dir = jnilibs_root / abi
                backup_dir = tx_backup / abi
                staged_dir = tx_staging / abi
                if target_dir.exists():
                    target_dir.replace(backup_dir)
                    moved_to_backup.append(abi)
                staged_dir.replace(target_dir)
                swapped_new.append(abi)
                stats = all_stats[abi]
                plugin_note = f", plugins 跳过: {stats['plugins']}" if stats["plugins"] else ""
                print(f"  [SWITCH] {abi} -> so: {stats['so']}, 排除: {stats['skipped']}{plugin_note}")
        except BaseException:
            # 反向恢复：先撤出已切换的新目录，再把备份原样迁回目标位置
            for abi in reversed(swapped_new):
                target_dir = jnilibs_root / abi
                if target_dir.exists():
                    try:
                        target_dir.replace(tx_staging / f"rollback-{abi}")
                    except OSError:
                        shutil.rmtree(target_dir, ignore_errors=True)
            for abi in reversed(moved_to_backup):
                backup_dir = tx_backup / abi
                target_dir = jnilibs_root / abi
                if backup_dir.exists() and not target_dir.exists():
                    backup_dir.replace(target_dir)
            shutil.rmtree(tx_staging, ignore_errors=True)
            shutil.rmtree(tx_backup, ignore_errors=True)
            raise
        else:
            shutil.rmtree(tx_backup, ignore_errors=True)
            shutil.rmtree(tx_staging, ignore_errors=True)

    if version is not None:
        _atomic_write_text(project_root / VERSION_FILE, version + "\n")
        print(f"  [VERSION] {VERSION_FILE}: {version}")

    return all_stats


def deploy_zip(archive: Path, abi: str, project_root: Path, with_plugins: bool, force: bool) -> dict:
    """兼容单 ABI 调用入口，委托给事务化的 `deploy_all_abis`。"""
    return deploy_all_abis(
        {abi: archive},
        [abi],
        project_root,
        with_plugins=with_plugins,
        force=force,
    )[abi]


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="下载并铺开 MaaFramework 的 Android .so")
    parser.add_argument("--repo", "-r", default=DEFAULT_GITHUB_REPO,
                        help=f"GitHub 仓库（owner/repo，默认 {DEFAULT_GITHUB_REPO}）")
    parser.add_argument("--tag", "-t", help="指定 release tag，默认取 latest")
    parser.add_argument("--skip-download", "-s", action="store_true", help="跳过下载，只用缓存")
    parser.add_argument("--abi", choices=["arm64-v8a", "x86_64", "all"], default="all",
                        help="只处理指定 ABI，默认全部")
    parser.add_argument("--with-plugins", action="store_true",
                        help="连 bin/plugins/ 下的示例插件一起打包")
    parser.add_argument("--force", "-f", action="store_true", help="jniLibs 与产物一致也重新铺")
    args = parser.parse_args(argv)
    install_proxy_opener()

    global API_BASE
    API_BASE = f"https://api.github.com/repos/{args.repo}"

    project_root = get_project_root()
    cache_dir = project_root / CACHE_DIR
    target_abis = list(ABI_MAP.values()) if args.abi == "all" else [args.abi]

    print("=" * 55)
    print("==> MaaFramework Android 产物部署")
    print("=" * 55)

    if not args.skip_download:
        tag_name, assets = get_release_assets(args.tag)
        if not is_supported_version(tag_name):
            print(f"[ERROR] {tag_name} 低于最低支持版本 {min_version_text()}（或解析不出版本号），拒绝安装")
            sys.exit(1)
        android_assets = find_android_assets(assets)
        if not android_assets:
            print("[ERROR] release 里没有 Android 产物，确认该 tag 是否包含 MAA-android-*.zip")
            sys.exit(1)

        print(f"\n[INFO] 找到 {len(android_assets)} 个 Android 产物:")
        for abi, info in android_assets.items():
            sha_hint = f", sha256={info['sha256'][:12]}..." if info.get("sha256") else ""
            print(f"  {abi}: {info['name']} ({info['size'] / (1024 * 1024):.1f} MB{sha_hint})")

        print(f"\n[DOWNLOAD] 缓存到 {cache_dir}")
        for abi, info in android_assets.items():
            if abi not in target_abis:
                continue
            dest = cache_dir / info["name"]
            if dest.exists():
                ok, reason = verify_archive_integrity(
                    dest,
                    expected_size=info["size"],
                    expected_sha256=info.get("sha256"),
                )
                if ok:
                    print(f"  [CACHE] {info['name']} 校验通过，跳过下载")
                    continue
                print(f"  [WARN] 缓存 {info['name']} 校验未通过（{reason}），重新下载")
            download_file(
                info["url"],
                dest,
                expected_size=info["size"],
                expected_sha256=info.get("sha256"),
            )
    else:
        print("[SKIP] 跳过下载，使用缓存")

    # 只铺这一个版本，缓存里的其他版本不参与
    cached = cached_archives(cache_dir) if cache_dir.is_dir() else {}
    if args.skip_download:
        version = args.tag or max(cached, key=version_key, default=None)
    else:
        version = tag_name
    if version is None:
        print(f"[ERROR] 缓存里没有 {min_version_text()} 及以上的 MAA-android-*.zip，先不带 --skip-download 跑一次")
        sys.exit(1)
    if not is_supported_version(version):
        print(f"[ERROR] {version} 低于最低支持版本 {min_version_text()}（或解析不出版本号），拒绝安装")
        sys.exit(1)
    archives = cached.get(version, {})
    missing = [abi for abi in target_abis if abi not in archives]
    if missing:
        print(f"[ERROR] 缓存里没有 {version} 的 {', '.join(missing)} 产物，先不带 --skip-download 跑一次")
        sys.exit(1)

    print(f"\n[DEPLOY] 统一暂存并原子铺开 {version}")
    try:
        deploy_all_abis(
            archives,
            target_abis,
            project_root,
            with_plugins=args.with_plugins,
            force=args.force,
            version=version,
        )
    except (zipfile.BadZipFile, ValueError, OSError) as e:
        print(f"[ERROR] 部署 {version} 失败并已保护旧 jniLibs 不受半覆盖影响：{e}")
        sys.exit(1)

    print("\n" + "=" * 55)
    print("[DONE] 部署完成")
    print("=" * 55)
    for abi in target_abis:
        jnilib_dir = project_root / JNILIBS_DIR / abi
        if not jnilib_dir.exists():
            continue
        so_files = sorted(f for f in jnilib_dir.iterdir() if f.suffix == ".so")
        total = sum(f.stat().st_size for f in so_files)
        print(f"  {abi}/: {len(so_files)} 个 so, {total / (1024 * 1024):.1f} MB")
        for f in so_files:
            print(f"    {f.name}  {f.stat().st_size / (1024 * 1024):.1f} MB")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
