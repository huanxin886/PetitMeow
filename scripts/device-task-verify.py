#!/usr/bin/env python3
"""PetitMeow 无线/USB 真机按任务子集自动化验证与录屏取证脚本（纯 Python 标准库）。

核心能力：
1. 零侵入 APK：复用仓库已有 `scripts/mcp/petitmeow_mcp_proxy.py` 安全 HTTP/ADB 通道，
   通过 `adb forward tcp:<port> tcp:<port>` 直连 Debug 构建内置的本地 MCP 服务；
2. 灵活筛选任务子集：支持 `--preset safe-smoke|daily|patrol|pond-bench` 或 `--tasks TaskA,TaskB`
   自由组合，并默认拦截不可逆/高消耗 C 档任务（除非显式传入 `--allow-destructive`）；
3. 全程取证落盘：同步拉流 `adb logcat -v threadtime -s MaaFw`、周期抓取虚拟屏画面
   （默认 MCP `capture_game_screen` 自动遮罩 UID，可选 `screencap -d` 并在编码期强制遮罩右下角 UID），
   并用 `ffmpeg` 按真实帧间隔封装 `.mp4` 录屏 + 脱敏摘要 `report.json`/`report.md`，
   便于 Gemini Helium 逐片审看验证真实游戏行为；
4. 安全与隐私红线：绝不硬编码或回显 Bearer Token、局域网 IP 或游戏 UID。
"""

from __future__ import annotations

import argparse
import base64
import copy
import json
import os
import re
import shutil
import subprocess
import sys
import threading
import time
from dataclasses import dataclass
from datetime import datetime, timezone
from pathlib import Path
from typing import Any, Sequence

REPO_ROOT = Path(__file__).resolve().parent.parent
MCP_PROXY_DIR = REPO_ROOT / "scripts" / "mcp"
if str(MCP_PROXY_DIR) not in sys.path:
    sys.path.insert(0, str(MCP_PROXY_DIR))

import petitmeow_mcp_proxy as mcp_proxy  # noqa: E402

PACKAGE_NAME = "io.github.huanxin886.petitmeow"
DEFAULT_REMOTE_PORT = mcp_proxy.DEFAULT_PORT
DEFAULT_LOCAL_PORT = mcp_proxy.DEFAULT_PORT
MAX_MCP_START_TIMEOUT_S = 28_800
_TOKEN_RE = re.compile(r"^[0-9a-f]{64}$")
_IPV4_RE = re.compile(r"\b(?:\d{1,3}\.){3}\d{1,3}(?::\d{1,5})?\b")
# 覆盖 JSON `"uid":"123456"` / `"uid": 123456` / `UID 123456` / `uid：123456`（与 UidMasker.kt 对齐）
_UID_RE = re.compile(r'(?i)("?\buid\b"?\s*[:\uFF1A=]?\s*"?)\d{4,15}\b')


@dataclass(frozen=True)
class TaskSpec:
    """单条实机验证任务规格。"""

    task: str
    max_seconds: int = 90
    use_saved_config: bool = True
    param_override: dict[str, Any] | None = None
    continuous: bool = False
    note: str = ""


# 不可逆消耗 / 强外部依赖任务黑名单（默认拒绝自动运行，须 --allow-destructive 才放行）
DESTRUCTIVE_OR_HIGH_RISK_TASKS: frozenset[str] = frozenset(
    {
        "PetitOpenMeteors",
        "PetitRedeemCodes",
        "PetitShopBulkBuy",
        "PetitAutoCooking",
        "PetitAssistCrafting",
        "PetitStaminaResupply",
        "PetitVisitStarCode",
        "PetitExtendedDaily",
        "PetitExtStarAnchor",
        "PetitExtYunguoCommission",
        "PetitExtCropMarket",
        "PetitExtPhoto78",
        "PetitExtRebelStone",
        "PetitExtNpcGift",
        "PetitExtLucaTree",
        "PetitAutoReel",
        "PetitAutoRhythm",
        "PetitRhythmChallenge",
    }
)


PRESETS: dict[str, tuple[TaskSpec, ...]] = {
    "safe-smoke": (
        TaskSpec(
            task="PetitStartApp",
            max_seconds=150,
            note="拉起游戏进入主世界（虚拟屏/前置就绪）",
        ),
        TaskSpec(
            task="PetitInspectUI",
            max_seconds=45,
            note="离线截屏与本地 OCR 诊断快照",
        ),
        TaskSpec(
            task="PetitAlbumSync",
            max_seconds=90,
            note="主世界只读同步图鉴进度",
        ),
        TaskSpec(
            task="PetitPlanetBlueprintBuild",
            max_seconds=60,
            param_override={
                "PetitPlanetBlueprintBuild": {
                    "custom_action_param": {"execution_mode": "dry_run"}
                }
            },
            note="强制 dry_run 只读预演（绝不落点）",
        ),
        TaskSpec(
            task="PetitCustomSequence",
            max_seconds=35,
            param_override={
                "PetitCustomSequence": {
                    "custom_action_param": {
                        "steps_json": (
                            '{"schemaVersion":1,"name":"verify_smoke",'
                            '"steps":[{"id":"s1","type":"wait","durationMs":800}]}'
                        )
                    }
                }
            },
            note="无害 800ms 等待动作序列冒烟",
        ),
    ),
    "daily": (
        TaskSpec(task="PetitClaimFootprints", max_seconds=90, note="领取络米足迹"),
        TaskSpec(task="PetitClaimMail", max_seconds=75, note="领取飞件箱（默认不删已读）"),
        TaskSpec(task="PetitClaimEvents", max_seconds=90, note="活动中心签到与领奖"),
        TaskSpec(task="PetitClaimEncyclopedia", max_seconds=75, note="领取万象收藏图鉴"),
        TaskSpec(task="PetitClaimBazaarDaily", max_seconds=75, note="领取星空街市日常"),
    ),
    "patrol": (
        TaskSpec(
            task="PetitInlandLakeFishing",
            max_seconds=60,
            continuous=True,
            param_override={
                "PetitInlandLakeFishing": {"custom_action_param": {"patrol_only": True}}
            },
            note="鱼塘路线无损纯巡逻（不抛竿）",
        ),
        TaskSpec(
            task="PetitCoastalFishing",
            max_seconds=60,
            continuous=True,
            param_override={
                "PetitCoastalFishing": {"custom_action_param": {"patrol_only": True}}
            },
            note="海岸路线无损纯巡逻（不抛竿）",
        ),
        TaskSpec(
            task="PetitAutoFlowerPicking",
            max_seconds=60,
            continuous=True,
            param_override={
                "PetitAutoFlowerPicking": {"custom_action_param": {"patrol_only": True}}
            },
            note="白线花田无损纯巡逻（不采摘）",
        ),
        TaskSpec(
            task="PetitAutoRecovery",
            max_seconds=45,
            param_override={
                "PetitAutoRecovery": {"custom_action_param": {"flow": "in_place_move"}}
            },
            note="原地脱困（跳过拜访回家）",
        ),
    ),
    "pond-bench": (
        TaskSpec(
            task="PetitInlandLakeFishing",
            max_seconds=180,
            continuous=True,
            note="鱼塘沿线实钓基准（限时自动停止）",
        ),
    ),
}


def redact_sensitive(text: object, token: str | None = None) -> str:
    """脱敏 Token、局域网 IP:Port 与明文 UID，严禁落盘隐私或凭据。"""
    out = mcp_proxy.scrub_token(text, token)
    out = _IPV4_RE.sub("<ip-redacted>", out)
    out = _UID_RE.sub(r"\1<uid-redacted>", out)
    return out


def read_local_properties(repo_root: Path) -> dict[str, str]:
    """解析根项目 `local.properties`（支持反斜杠转义与 `:`/`=` 分隔）。"""
    path = repo_root / "local.properties"
    if not path.is_file():
        return {}
    props: dict[str, str] = {}
    for raw_line in path.read_text(encoding="utf-8", errors="replace").splitlines():
        line = raw_line.strip()
        if not line or line.startswith("#") or line.startswith("!"):
            continue
        sep = -1
        escaped = False
        for i, ch in enumerate(line):
            if escaped:
                escaped = False
                continue
            if ch == "\\":
                escaped = True
                continue
            if ch in ("=", ":"):
                sep = i
                break
        if sep <= 0:
            continue
        key = line[:sep].strip().replace("\\:", ":").replace("\\=", "=").replace("\\\\", "\\")
        val = line[sep + 1 :].strip().replace("\\:", ":").replace("\\=", "=").replace("\\\\", "\\")
        if key:
            props[key] = val
    return props


def resolve_mcp_token(repo_root: Path, explicit_token: str | None = None) -> str:
    """按 dev-env.ps1 同源优先级读取 64-hex Debug Token，绝不回显原值。"""
    candidates = [
        ("arg:--token", explicit_token),
        ("env:PETITMEOW_MCP_TOKEN", os.environ.get("PETITMEOW_MCP_TOKEN")),
        ("env:PETIT_MCP_DEBUG_TOKEN", os.environ.get("PETIT_MCP_DEBUG_TOKEN")),
    ]
    props = read_local_properties(repo_root)
    candidates.append(("local.properties", props.get("petit.mcp.debug.token")))

    for source, raw in candidates:
        if raw is None or not raw.strip():
            continue
        val = raw.strip()
        if not _TOKEN_RE.fullmatch(val):
            raise ValueError(
                f"Invalid MCP token format from {source} (len={len(val)}); expected 64 lowercase hex"
            )
        return val
    raise ValueError(
        "Missing MCP token: set PETITMEOW_MCP_TOKEN / PETIT_MCP_DEBUG_TOKEN or local.properties(petit.mcp.debug.token)"
    )


def resolve_adb_path(repo_root: Path, explicit: str | None = None) -> str:
    if explicit:
        if Path(explicit).is_file():
            return str(Path(explicit).resolve())
        found = shutil.which(explicit)
        if found:
            return found
        raise FileNotFoundError(f"Explicit adb not found: {explicit}")
    from_path = shutil.which("adb")
    if from_path:
        return from_path
    exe = "adb.exe" if os.name == "nt" else "adb"
    props = read_local_properties(repo_root)
    sdk_candidates: list[Path] = []
    for env_key in ("ANDROID_HOME", "ANDROID_SDK_ROOT"):
        v = os.environ.get(env_key)
        if v:
            sdk_candidates.append(Path(v))
    if props.get("sdk.dir"):
        sdk_candidates.append(Path(props["sdk.dir"]))
    local_app = os.environ.get("LOCALAPPDATA")
    if local_app:
        sdk_candidates.append(Path(local_app) / "Android" / "Sdk")
    sdk_candidates.append(Path.home() / "Android" / "Sdk")
    for root in sdk_candidates:
        cand = root / "platform-tools" / exe
        if cand.is_file():
            return str(cand)
    raise FileNotFoundError("Unable to locate adb executable; pass --adb explicitly")


def resolve_ffmpeg_path(explicit: str | None = None) -> str | None:
    if explicit:
        return str(Path(explicit).resolve()) if Path(explicit).is_file() else shutil.which(explicit)
    from_path = shutil.which("ffmpeg")
    if from_path:
        return from_path
    cand = Path.home() / "ffmpeg" / "bin" / ("ffmpeg.exe" if os.name == "nt" else "ffmpeg")
    return str(cand) if cand.is_file() else None


def load_public_task_names(repo_root: Path) -> set[str]:
    """从 `resource/interface.json` 读取全部公开任务 entry 名称用于前置校验。"""
    iface_path = repo_root / "resource" / "interface.json"
    if not iface_path.is_file():
        return set()
    data = json.loads(iface_path.read_text(encoding="utf-8"))
    names: set[str] = set()
    for item in data.get("task", []):
        if isinstance(item, dict):
            entry = item.get("entry") or item.get("name")
            if isinstance(entry, str) and entry.strip():
                names.add(entry.strip())
    return names


def _deep_merge_dicts(base: dict[str, Any], extra: dict[str, Any]) -> dict[str, Any]:
    """递归深合并字典，避免外层覆写整块抹除预设的 `dry_run` / `patrol_only` 安全字段。"""
    merged = copy.deepcopy(base)
    for k, v in extra.items():
        if isinstance(v, dict) and isinstance(merged.get(k), dict):
            merged[k] = _deep_merge_dicts(merged[k], v)
        else:
            merged[k] = copy.deepcopy(v)
    return merged


def _merge_overrides(
    base: dict[str, Any] | None,
    extra: dict[str, Any] | None,
    *,
    preserve_base_keys: bool = False,
) -> dict[str, Any] | None:
    if base is None and extra is None:
        return None
    if base is None:
        return copy.deepcopy(extra)
    if extra is None:
        return copy.deepcopy(base)
    if preserve_base_keys:
        # 安全预设优先保留 base 中显式声明的安全护栏字段（如 dry_run / patrol_only），同时允许附加其他调参
        return _deep_merge_dicts(extra, base)
    return _deep_merge_dicts(base, extra)


def compute_start_timeout_seconds(max_seconds: int) -> int:
    """将 start_task 超时钳制在服务端合法范围 [15, 28800]。"""
    return max(15, min(MAX_MCP_START_TIMEOUT_S, int(max_seconds) + 30))


def build_task_plan(
    presets: Sequence[str],
    tasks: Sequence[str],
    *,
    max_seconds_override: int | None = None,
    param_override_json: str | None = None,
    use_saved_config: bool = True,
    allow_destructive: bool = False,
    allow_unknown_task: bool = False,
    known_tasks: set[str] | None = None,
) -> list[TaskSpec]:
    """解析 `--preset` 与 `--tasks` 组合并执行公开任务白名单、时长范围及安全红线校验。"""
    if max_seconds_override is not None:
        if max_seconds_override < 5 or max_seconds_override > MAX_MCP_START_TIMEOUT_S - 30:
            raise ValueError(
                f"--max-seconds must be in 5..{MAX_MCP_START_TIMEOUT_S - 30} (got {max_seconds_override})"
            )

    global_override: dict[str, Any] | None = None
    if param_override_json:
        parsed = json.loads(param_override_json)
        if not isinstance(parsed, dict):
            raise ValueError("--param-override-json must decode to a JSON object")
        global_override = parsed

    plan: list[TaskSpec] = []
    for preset_name in presets:
        key = preset_name.strip().lower()
        if not key:
            continue
        if key not in PRESETS:
            raise ValueError(f"Unknown preset '{preset_name}'; valid: {', '.join(sorted(PRESETS))}")
        for spec in PRESETS[key]:
            merged_override = _merge_overrides(
                spec.param_override,
                global_override,
                preserve_base_keys=not allow_destructive,
            )
            plan.append(
                TaskSpec(
                    task=spec.task,
                    max_seconds=spec.max_seconds if max_seconds_override is None else max_seconds_override,
                    use_saved_config=use_saved_config and spec.use_saved_config,
                    param_override=merged_override,
                    continuous=spec.continuous,
                    note=spec.note,
                )
            )

    for raw in tasks:
        for name in raw.split(","):
            t = name.strip()
            if not t:
                continue
            plan.append(
                TaskSpec(
                    task=t,
                    max_seconds=90 if max_seconds_override is None else max_seconds_override,
                    use_saved_config=use_saved_config,
                    param_override=copy.deepcopy(global_override),
                    continuous=False,
                    note="custom task selection",
                )
            )

    if not plan:
        raise ValueError("No tasks selected: specify --preset and/or --tasks")

    for spec in plan:
        if not allow_unknown_task and known_tasks and spec.task not in known_tasks:
            raise ValueError(
                f"Unknown task '{spec.task}' (not in resource/interface.json); "
                "pass --allow-unknown-task to bypass"
            )
        if not allow_destructive and spec.task in DESTRUCTIVE_OR_HIGH_RISK_TASKS:
            raise ValueError(
                f"Task '{spec.task}' is classified as destructive/high-risk; "
                "pass --allow-destructive to explicitly authorize running it"
            )
    return plan


def discover_device_serial(
    adb: str,
    explicit_serial: str | None = None,
    device_model: str | None = None,
) -> tuple[str, str]:
    """定位目标设备序列号与机型；指定 `--device-model` 时支持自动通过 mDNS 连接无线调试设备。"""
    if explicit_serial:
        model = _get_device_model(adb, explicit_serial)
        return explicit_serial, model

    def _scan_attached() -> list[tuple[str, str]]:
        proc = subprocess.run([adb, "devices"], check=False, capture_output=True, text=True, timeout=10)
        found: list[tuple[str, str]] = []
        for line in proc.stdout.splitlines():
            parts = line.strip().split()
            if len(parts) >= 2 and parts[1] == "device":
                serial = parts[0]
                found.append((serial, _get_device_model(adb, serial)))
        return found

    attached = _scan_attached()
    if device_model:
        target = device_model.strip().lower()
        for serial, model in attached:
            if target in model.lower():
                return serial, model
        mdns = subprocess.run([adb, "mdns", "services"], check=False, capture_output=True, text=True, timeout=10)
        for line in mdns.stdout.splitlines():
            if "_adb-tls-connect._tcp" in line:
                ep = line.strip().split()[-1]
                subprocess.run([adb, "connect", ep], check=False, capture_output=True, text=True, timeout=10)
        attached = _scan_attached()
        for serial, model in attached:
            if target in model.lower():
                return serial, model
        raise RuntimeError(f"No connected ADB device matching model '{device_model}'")

    if len(attached) == 1:
        return attached[0]
    if not attached:
        raise RuntimeError("No ADB devices connected")
    models = ", ".join(m or "unknown" for _, m in attached)
    raise RuntimeError(f"Multiple ADB devices attached ({models}); specify --device-model or --serial")


def _get_device_model(adb: str, serial: str) -> str:
    proc = subprocess.run(
        [adb, "-s", serial, "shell", "getprop", "ro.product.model"],
        check=False,
        capture_output=True,
        text=True,
        timeout=8,
    )
    return proc.stdout.strip()


class McpClient:
    """轻量 JSON-RPC MCP 客户端，复用 petitmeow_mcp_proxy 安全通道。"""

    def __init__(self, url: str, host_header: str, token: str, timeout: float = 60.0) -> None:
        self.url = url
        self.host_header = host_header
        self.token = token
        self.timeout = timeout
        self.opener = mcp_proxy.build_secure_opener()
        self._req_id = 0

    def call_tool(
        self,
        name: str,
        arguments: dict[str, Any] | None = None,
        *,
        timeout: float | None = None,
    ) -> dict[str, Any]:
        self._req_id += 1
        payload = {
            "jsonrpc": "2.0",
            "id": self._req_id,
            "method": "tools/call",
            "params": {
                "name": name,
                "arguments": arguments or {},
            },
        }
        raw = json.dumps(payload, ensure_ascii=False, separators=(",", ":")).encode("utf-8")
        _, body = mcp_proxy.forward_jsonrpc(
            self.url,
            self.host_header,
            self.token,
            raw,
            timeout=timeout or self.timeout,
            opener=self.opener,
        )
        text = body.decode("utf-8", errors="replace").strip()
        if text.startswith("data:") or "\ndata:" in text:
            for line in reversed(text.splitlines()):
                if line.startswith("data:"):
                    text = line[5:].strip()
                    break
        envelope = json.loads(text)
        if "error" in envelope and envelope["error"] is not None:
            raise RuntimeError(redact_sensitive(f"MCP JSON-RPC error: {envelope['error']}", self.token))
        result = envelope.get("result") or {}
        content = result.get("content") or []
        parsed_data: Any = None
        images: list[dict[str, str]] = []
        raw_texts: list[str] = []
        for item in content:
            if not isinstance(item, dict):
                continue
            ctype = item.get("type")
            if ctype == "text" and isinstance(item.get("text"), str):
                raw_texts.append(item["text"])
                if parsed_data is None:
                    try:
                        parsed_data = json.loads(item["text"])
                    except ValueError:
                        parsed_data = {"text": item["text"]}
            elif ctype == "image" and isinstance(item.get("data"), str):
                images.append(
                    {
                        "data": item["data"],
                        "mimeType": str(item.get("mimeType") or "image/jpeg"),
                    }
                )
        return {
            "isError": bool(result.get("isError", False)),
            "data": parsed_data if parsed_data is not None else {},
            "images": images,
            "raw_texts": raw_texts,
        }


def find_virtual_display_sf_id(adb: str, serial: str) -> str | None:
    try:
        proc = subprocess.run(
            [adb, "-s", serial, "shell", "dumpsys SurfaceFlinger --display-id"],
            check=False,
            capture_output=True,
            text=True,
            timeout=10,
        )
    except Exception:
        return None
    for line in proc.stdout.splitlines():
        if "MaaFwVirtualDisplay" in line or "Virtual" in line:
            m = re.search(r"Display\s+(\d+)", line)
            if m:
                return m.group(1)
    return None


def capture_frame_mcp(client: McpClient, out_path: Path, tag: str, quality: int = 78) -> bool:
    """通过 MCP `capture_game_screen` 抓取单帧（服务端自动遮罩右下角 UID）。"""
    try:
        res = client.call_tool(
            "capture_game_screen",
            {
                "tag": tag,
                "mask_uid": True,
                "format": "jpeg",
                "quality": quality,
                "inline_base64": True,
            },
            timeout=20.0,
        )
        if res["isError"] or not res["images"]:
            return False
        img_bytes = base64.b64decode(res["images"][0]["data"])
        out_path.parent.mkdir(parents=True, exist_ok=True)
        out_path.write_bytes(img_bytes)
        return out_path.stat().st_size > 100
    except Exception:
        return False


def capture_frame_screencap(adb: str, serial: str, sf_id: str, out_path: Path) -> bool:
    """通过 `adb exec-out screencap -p -d <sf_id>` 抓取虚拟屏 PNG（视频封装期强制遮罩右下角 UID）。"""
    try:
        proc = subprocess.run(
            [adb, "-s", serial, "exec-out", "screencap", "-p", "-d", sf_id],
            check=False,
            capture_output=True,
            timeout=10,
        )
        if proc.returncode == 0 and proc.stdout.startswith(b"\x89PNG"):
            out_path.parent.mkdir(parents=True, exist_ok=True)
            out_path.write_bytes(proc.stdout)
            return True
    except Exception:
        pass
    return False


def encode_frames_to_mp4(
    ffmpeg_bin: str | None,
    timed_frames: Sequence[tuple[Path, float]],
    out_mp4: Path,
    *,
    mask_uid_in_video: bool = False,
) -> bool:
    """按真实采集时间戳间隔把单一格式帧序列封装为 MP4，必要时在编码期遮罩右下角 UID。"""
    if not ffmpeg_bin or len(timed_frames) < 2:
        return False
    # 仅保留与首帧扩展名一致的帧，防止 concat demuxer 混入不同编码格式失败
    primary_ext = timed_frames[0][0].suffix.lower()
    consistent_frames = [(p, ts) for p, ts in timed_frames if p.suffix.lower() == primary_ext]
    if len(consistent_frames) < 2:
        return False

    list_file = out_mp4.with_suffix(".concat.txt")
    lines: list[str] = []
    for idx, (frame_path, ts) in enumerate(consistent_frames):
        escaped = str(frame_path.resolve()).replace("\\", "/").replace("'", "'\\''")
        lines.append(f"file '{escaped}'")
        if idx + 1 < len(consistent_frames):
            dur = max(0.15, min(5.0, consistent_frames[idx + 1][1] - ts))
        else:
            dur = 0.8
        lines.append(f"duration {dur:.3f}")
    last_escaped = str(consistent_frames[-1][0].resolve()).replace("\\", "/").replace("'", "'\\''")
    lines.append(f"file '{last_escaped}'")
    list_file.write_text("\n".join(lines) + "\n", encoding="utf-8")

    vf = "scale=trunc(iw/2)*2:trunc(ih/2)*2"
    if mask_uid_in_video:
        vf = "drawbox=x=iw*0.80:y=ih*0.92:w=iw*0.20:h=ih*0.08:color=black@1.0:t=fill," + vf

    try:
        proc = subprocess.run(
            [
                ffmpeg_bin,
                "-y",
                "-loglevel",
                "error",
                "-f",
                "concat",
                "-safe",
                "0",
                "-i",
                str(list_file),
                "-vf",
                vf,
                "-vsync",
                "vfr",
                "-c:v",
                "libx264",
                "-preset",
                "veryfast",
                "-crf",
                "25",
                "-pix_fmt",
                "yuv420p",
                "-movflags",
                "+faststart",
                str(out_mp4),
            ],
            check=False,
            capture_output=True,
            text=True,
            timeout=120,
        )
        return proc.returncode == 0 and out_mp4.is_file() and out_mp4.stat().st_size > 0
    finally:
        try:
            list_file.unlink(missing_ok=True)
        except OSError:
            pass


def start_logcat_stream(adb: str, serial: str, out_log: Path, token: str) -> tuple[subprocess.Popen[bytes], threading.Thread]:
    """异步拉流 `MaaFw` 日志（`-T 1` 不清设备全局缓冲），实时脱敏落盘。"""
    out_log.parent.mkdir(parents=True, exist_ok=True)
    proc = subprocess.Popen(
        [adb, "-s", serial, "logcat", "-v", "threadtime", "-T", "1", "-s", "MaaFw:*", "AndroidRuntime:E"],
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
    )

    def _pump() -> None:
        assert proc.stdout is not None
        try:
            with out_log.open("w", encoding="utf-8", errors="replace") as fh:
                for raw in proc.stdout:
                    line = raw.decode("utf-8", errors="replace")
                    fh.write(redact_sensitive(line, token))
                    fh.flush()
        except (OSError, ValueError):
            pass

    t = threading.Thread(target=_pump, daemon=True)
    t.start()
    return proc, t


def stop_logcat_stream(proc: subprocess.Popen[bytes] | None, thread: threading.Thread | None) -> None:
    if proc is not None:
        try:
            proc.terminate()
            proc.wait(timeout=3)
        except Exception:
            try:
                proc.kill()
            except Exception:
                pass
            try:
                proc.wait(timeout=3)
            except Exception:
                pass
        if proc.stdout is not None:
            try:
                proc.stdout.close()
            except OSError:
                pass
    if thread is not None:
        thread.join(timeout=2)


def summarize_log_file(log_path: Path) -> dict[str, Any]:
    """统计单任务日志中的关键事件、告警、错误与 `@@PETIT` 指标条数。"""
    if not log_path.is_file():
        return {"lines": 0, "metric_lines": 0, "error_count": 0, "warning_count": 0, "errors": [], "warnings": [], "tail": []}
    lines = log_path.read_text(encoding="utf-8", errors="replace").splitlines()
    errors: list[str] = []
    warnings: list[str] = []
    metric_lines = 0
    for ln in lines:
        if "@@PETIT:METRIC@@" in ln:
            metric_lines += 1
        if "@@PETIT:ERR@@" in ln or " E MaaFw" in ln or "FATAL EXCEPTION" in ln:
            if len(errors) < 25:
                errors.append(ln[-260:])
        elif "@@PETIT:WARN@@" in ln or " W MaaFw" in ln:
            if len(warnings) < 25:
                warnings.append(ln[-260:])
    return {
        "lines": len(lines),
        "metric_lines": metric_lines,
        "error_count": len(errors),
        "warning_count": len(warnings),
        "errors": errors[:12],
        "warnings": warnings[:12],
        "tail": [ln[-260:] for ln in lines[-25:]],
    }


def _extract_execution_state(status_data: dict[str, Any], execution_id: str | None) -> tuple[bool, bool, str | None]:
    """从 `get_task_status` 响应判断目标 `execution_id` 是否活跃或已完结，避免异步滞后误判。

    返回 `(is_busy, execution_finished, history_status)`。
    """
    busy = bool(status_data.get("busy"))
    if not execution_id:
        return busy, False, None
    active = status_data.get("active_execution")
    if isinstance(active, dict) and active.get("execution_id") == execution_id:
        return busy, False, None
    history = status_data.get("history")
    if isinstance(history, list):
        for item in history:
            if isinstance(item, dict) and item.get("execution_id") == execution_id:
                ended = item.get("ended_at_ms") is not None
                h_status = str(item.get("status") or "")
                if ended or (h_status and h_status not in ("running", "preparing", "started")):
                    return busy, True, h_status or None
    return busy, False, None


def run_single_task(
    index: int,
    spec: TaskSpec,
    *,
    client: McpClient,
    adb: str,
    serial: str,
    out_dir: Path,
    ffmpeg_bin: str | None,
    capture_mode: str,
    interval_s: float,
    token: str,
) -> dict[str, Any]:
    task_dir = out_dir / f"{index:02d}_{spec.task}"
    frames_dir = task_dir / "frames"
    frames_dir.mkdir(parents=True, exist_ok=True)
    log_path = task_dir / "logcat.log"
    mp4_path = task_dir / "recording.mp4"

    # 1. 确保开始前 Runner 处于空闲态（严格检查 isError）
    pre_status = client.call_tool("get_task_status", {"log_limit": 5})
    if (not pre_status["isError"]) and isinstance(pre_status["data"], dict) and pre_status["data"].get("busy"):
        client.call_tool("stop_task", {"wait_seconds": 15.0})
        time.sleep(1.0)

    log_proc: subprocess.Popen[bytes] | None = None
    log_thread: threading.Thread | None = None
    timed_frames: list[tuple[Path, float]] = []
    accepted = False
    start_error: str | None = None
    execution_id: str | None = None
    stopped_by_budget = False
    last_status_data: dict[str, Any] = {}
    history_status: str | None = None
    observed_our_exec = False
    active_backend: str = capture_mode
    sf_id: str | None = None
    uid_masked = True
    wall_start = datetime.now(timezone.utc).isoformat()
    t_start = time.monotonic()

    try:
        log_proc, log_thread = start_logcat_stream(adb, serial, log_path, token)

        # 单任务内锁定单一帧格式（避免 .jpg/.png 混入同一 concat 列表导致 ffmpeg 失败）
        if capture_mode == "screencap":
            sf_id = find_virtual_display_sf_id(adb, serial)
            active_backend = "screencap"
            uid_masked = False
        elif capture_mode == "mcp":
            active_backend = "mcp"
            uid_masked = True
        elif capture_mode == "auto":
            # 先尝试 MCP（带 UID 遮罩），失败再锁定 screencap
            active_backend = "mcp"
            uid_masked = True
        else:
            active_backend = "none"

        def _grab(frame_name: str, *, allow_fallback_switch: bool = False) -> bool:
            nonlocal active_backend, sf_id, uid_masked
            if active_backend == "none":
                return False
            now = time.monotonic()
            if active_backend == "mcp":
                p = frames_dir / f"{frame_name}.jpg"
                if capture_frame_mcp(client, p, tag=f"v_{spec.task}_{frame_name}"):
                    timed_frames.append((p, now))
                    return True
                if allow_fallback_switch and capture_mode == "auto" and not timed_frames:
                    sf_id = find_virtual_display_sf_id(adb, serial)
                    if sf_id:
                        p_png = frames_dir / f"{frame_name}.png"
                        if capture_frame_screencap(adb, serial, sf_id, p_png):
                            active_backend = "screencap"
                            uid_masked = False
                            timed_frames.append((p_png, now))
                            return True
                return False
            if active_backend == "screencap":
                if sf_id is None:
                    sf_id = find_virtual_display_sf_id(adb, serial)
                if sf_id:
                    p_png = frames_dir / f"{frame_name}.png"
                    if capture_frame_screencap(adb, serial, sf_id, p_png):
                        timed_frames.append((p_png, now))
                        return True
            return False

        _grab("0000_before", allow_fallback_switch=True)

        start_args: dict[str, Any] = {
            "task": spec.task,
            "use_saved_config": spec.use_saved_config,
            "timeout_seconds": compute_start_timeout_seconds(spec.max_seconds),
        }
        if spec.param_override:
            start_args["param_override"] = spec.param_override

        start_res = client.call_tool("start_task", start_args, timeout=30.0)
        accepted = (not start_res["isError"]) and bool(
            isinstance(start_res["data"], dict) and start_res["data"].get("accepted")
        )
        if accepted and isinstance(start_res["data"], dict):
            raw_exec_id = start_res["data"].get("execution_id")
            execution_id = str(raw_exec_id) if raw_exec_id else None
        else:
            start_error = redact_sensitive(start_res["data"], token)

        # 从 start_task 被受理之后开始计单任务执行预算，不被前置抓帧消耗预算或误触发早退
        t_start = time.monotonic()
        frame_idx = 1
        last_poll = 0.0

        if accepted:
            time.sleep(0.8)
            while True:
                now = time.monotonic()
                elapsed = now - t_start
                if now - last_poll >= 2.5:
                    st = client.call_tool("get_task_status", {"log_limit": 20}, timeout=20.0)
                    last_poll = now
                    if (not st["isError"]) and isinstance(st["data"], dict):
                        last_status_data = st["data"]
                        busy, exec_finished, h_status = _extract_execution_state(last_status_data, execution_id)
                        if h_status:
                            history_status = h_status
                        active_exec = last_status_data.get("active_execution")
                        if busy and (
                            execution_id is None
                            or (isinstance(active_exec, dict) and active_exec.get("execution_id") == execution_id)
                        ):
                            observed_our_exec = True
                        if exec_finished:
                            break
                        if not busy and (observed_our_exec or elapsed >= 8.0):
                            break
                if elapsed >= spec.max_seconds:
                    stopped_by_budget = True
                    client.call_tool("stop_task", {"wait_seconds": 15.0}, timeout=25.0)
                    st_after = client.call_tool("get_task_status", {"log_limit": 25}, timeout=20.0)
                    if (not st_after["isError"]) and isinstance(st_after["data"], dict):
                        last_status_data = st_after["data"]
                        _, _, h_status = _extract_execution_state(last_status_data, execution_id)
                        if h_status:
                            history_status = h_status
                    break
                if active_backend != "none":
                    _grab(f"{frame_idx:04d}", allow_fallback_switch=(frame_idx == 1))
                    frame_idx += 1
                sleep_left = max(0.15, interval_s - (time.monotonic() - now))
                time.sleep(sleep_left)
        _grab("9999_after", allow_fallback_switch=False)
    finally:
        if accepted:
            try:
                st_chk = client.call_tool("get_task_status", {"log_limit": 25}, timeout=15.0)
                if (not st_chk["isError"]) and isinstance(st_chk["data"], dict):
                    last_status_data = st_chk["data"]
                    if last_status_data.get("busy"):
                        client.call_tool("stop_task", {"wait_seconds": 15.0}, timeout=25.0)
                        st_fin = client.call_tool("get_task_status", {"log_limit": 25}, timeout=15.0)
                        if (not st_fin["isError"]) and isinstance(st_fin["data"], dict):
                            last_status_data = st_fin["data"]
                    _, _, h_status = _extract_execution_state(last_status_data, execution_id)
                    if h_status:
                        history_status = h_status
            except Exception:
                pass
        stop_logcat_stream(log_proc, log_thread)

    elapsed_s = round(time.monotonic() - t_start, 2)
    video_ok = encode_frames_to_mp4(
        ffmpeg_bin,
        timed_frames,
        mp4_path,
        mask_uid_in_video=not uid_masked,
    )
    log_stats = summarize_log_file(log_path)

    if not accepted:
        latest_result = "rejected"
    else:
        latest_result = str(history_status or last_status_data.get("latest_result") or "")
    mcp_recent_logs = (
        [
            redact_sensitive(x, token)
            for x in (last_status_data.get("recent_logs") or last_status_data.get("logs") or [])
        ]
        if accepted
        else []
    )

    summary = {
        "index": index,
        "task": spec.task,
        "note": spec.note,
        "execution_id": execution_id,
        "started_utc": wall_start,
        "elapsed_s": elapsed_s,
        "max_seconds": spec.max_seconds,
        "continuous": spec.continuous,
        "accepted": accepted,
        "start_error": start_error,
        "stopped_by_budget": stopped_by_budget,
        "latest_result": latest_result,
        "capture_backend": active_backend,
        "uid_masked": uid_masked or video_ok,
        "frame_count": len(timed_frames),
        "video_path": str(mp4_path) if video_ok else None,
        "logcat_path": str(log_path),
        "log_stats": log_stats,
        "mcp_recent_logs": mcp_recent_logs[-20:],
    }
    (task_dir / "summary.json").write_text(
        json.dumps(summary, ensure_ascii=False, indent=2) + "\n",
        encoding="utf-8",
    )
    return summary


def write_markdown_report(out_dir: Path, device_model: str, results: Sequence[dict[str, Any]]) -> Path:
    md_path = out_dir / "report.md"
    lines = [
        f"# PetitMeow 真机分批验证汇总（{device_model}）",
        "",
        "| # | 任务 | 时长(s) | 结果 (`latest_result`) | 限时截断 | 帧数 | 录屏 | 告警/报错 |",
        "| :-: | :--- | :-: | :--- | :-: | :-: | :--- | :-: |",
    ]
    for r in results:
        ls = r.get("log_stats") or {}
        vid = Path(r["video_path"]).name if r.get("video_path") else "无"
        lines.append(
            f"| {r['index']:02d} | `{r['task']}` | {r['elapsed_s']} | `{r.get('latest_result') or 'unknown'}` "
            f"| {'是' if r.get('stopped_by_budget') else '否'} | {r.get('frame_count', 0)} | {vid} "
            f"| W:{ls.get('warning_count', 0)} / E:{ls.get('error_count', 0)} |"
        )
    md_path.write_text("\n".join(lines) + "\n", encoding="utf-8")
    return md_path


def parse_args(argv: Sequence[str] | None = None) -> argparse.Namespace:
    p = argparse.ArgumentParser(
        description="PetitMeow 无线/USB 真机按任务子集自动化验证与录屏取证工具",
    )
    p.add_argument("--preset", action="append", default=[], help=f"预置安全任务集（可多选）: {', '.join(sorted(PRESETS))}")
    p.add_argument("--tasks", action="append", default=[], help="指定任务名列表（逗号分隔或重复传入）")
    p.add_argument("--max-seconds", type=int, default=None, help="覆盖每任务最大运行时长（秒，5..28770）")
    p.add_argument("--param-override-json", default=None, help="附加到所选任务的 pipeline_override JSON 对象")
    p.add_argument("--no-saved-config", action="store_true", help="忽略手机当前配置页选项，使用界面默认值")
    p.add_argument("--allow-destructive", action="store_true", help="显式放行 C 档不可逆/消耗类任务")
    p.add_argument("--allow-unknown-task", action="store_true", help="跳过 resource/interface.json 公开任务白名单校验")
    p.add_argument("--device-model", default=None, help="按 ro.product.model 匹配目标设备（如 RMX3888，支持自动 mDNS 建连）")
    p.add_argument("--serial", default=None, help="显式指定 ADB 设备序列号")
    p.add_argument("--adb", default=None, help="显式指定 adb 路径")
    p.add_argument("--ffmpeg", default=None, help="显式指定 ffmpeg 路径")
    p.add_argument("--token", default=None, help="显式传入 MCP Bearer Token（推荐改为环境变量或 local.properties）")
    p.add_argument("--local-port", type=int, default=DEFAULT_LOCAL_PORT)
    p.add_argument("--remote-port", type=int, default=DEFAULT_REMOTE_PORT)
    p.add_argument("--capture-mode", choices=("mcp", "auto", "screencap", "none"), default="mcp", help="帧采集方式（默认 mcp 自动遮罩 UID）")
    p.add_argument("--interval-ms", type=int, default=900, help="采样间隔毫秒（默认 900ms，约 1.1fps）")
    p.add_argument("--out-dir", default=None, help="取证输出目录（默认写入系统临时目录，不污染 Git 仓库）")
    p.add_argument("--list-presets", action="store_true", help="列出全部预置任务集与安全分级后退出")
    p.add_argument("--dry-run", action="store_true", help="仅校验任务计划与安全门禁，不连接设备也不执行")
    return p.parse_args(argv)


def main(argv: Sequence[str] | None = None) -> int:
    args = parse_args(argv)
    if args.list_presets:
        for name, specs in PRESETS.items():
            print(f"[{name}] ({len(specs)} tasks)")
            for s in specs:
                print(f"  - {s.task} (max={s.max_seconds}s): {s.note}")
        print(f"[destructive-blocked] ({len(DESTRUCTIVE_OR_HIGH_RISK_TASKS)} tasks): {', '.join(sorted(DESTRUCTIVE_OR_HIGH_RISK_TASKS))}")
        return 0

    known_tasks = load_public_task_names(REPO_ROOT)
    plan = build_task_plan(
        args.preset,
        args.tasks,
        max_seconds_override=args.max_seconds,
        param_override_json=args.param_override_json,
        use_saved_config=not args.no_saved_config,
        allow_destructive=args.allow_destructive,
        allow_unknown_task=args.allow_unknown_task,
        known_tasks=known_tasks,
    )

    if args.dry_run:
        print(json.dumps([spec.__dict__ for spec in plan], ensure_ascii=False, indent=2))
        return 0

    adb = resolve_adb_path(REPO_ROOT, args.adb)
    ffmpeg_bin = resolve_ffmpeg_path(args.ffmpeg)
    token = resolve_mcp_token(REPO_ROOT, args.token)
    try:
        serial, model = discover_device_serial(adb, args.serial, args.device_model)
        url, host_header = mcp_proxy.setup_adb_forward(adb, serial, args.local_port, args.remote_port)
    except Exception as err:
        raise RuntimeError(redact_sensitive(err, token)) from None

    stamp = datetime.now().strftime("%Y%m%d_%H%M%S")
    default_root = Path(os.environ.get("TEMP") or "/tmp") / "petitmeow-device-verify" / f"{model or 'device'}_{stamp}"
    out_dir = Path(args.out_dir).resolve() if args.out_dir else default_root
    out_dir.mkdir(parents=True, exist_ok=True)

    client = McpClient(url, host_header, token)
    status_probe = client.call_tool("get_task_status", {"log_limit": 1}, timeout=15.0)
    if status_probe["isError"]:
        raise RuntimeError(redact_sensitive(f"MCP probe failed: {status_probe['data']}", token))

    print(f"[verify] device={model or 'unknown'} tasks={len(plan)} capture={args.capture_mode} out={out_dir}")
    results: list[dict[str, Any]] = []
    interval_s = max(0.3, args.interval_ms / 1000.0)
    for idx, spec in enumerate(plan, start=1):
        print(f"[verify] ({idx}/{len(plan)}) starting {spec.task} (max={spec.max_seconds}s)...")
        res = run_single_task(
            idx,
            spec,
            client=client,
            adb=adb,
            serial=serial,
            out_dir=out_dir,
            ffmpeg_bin=ffmpeg_bin,
            capture_mode=args.capture_mode,
            interval_s=interval_s,
            token=token,
        )
        results.append(res)
        print(
            f"[verify] ({idx}/{len(plan)}) finished {spec.task}: "
            f"result={res['latest_result']} elapsed={res['elapsed_s']}s "
            f"frames={res['frame_count']} video={bool(res['video_path'])}"
        )

    report = {
        "device_model": model,
        "generated_utc": datetime.now(timezone.utc).isoformat(),
        "out_dir": str(out_dir),
        "results": results,
    }
    (out_dir / "report.json").write_text(json.dumps(report, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    md_path = write_markdown_report(out_dir, model or "device", results)
    print(f"[verify] report written: {md_path}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
