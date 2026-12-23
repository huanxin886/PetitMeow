#!/usr/bin/env python3
"""scripts/ 共享纯标准库工具模块：原子写盘、SHA-256、ZIP 体积度量、PNG 编码原语与 ONNX 量化辅助。"""

from __future__ import annotations

import hashlib
import io
import os
import struct
import tempfile
import zipfile
import zlib
from pathlib import Path
from typing import Any, Callable, Dict, Iterable, List, Optional, Sequence, Tuple

# 与 Java/Gradle Zip 任务默认 Deflater.DEFAULT_COMPRESSION (-1 -> zlib 6) 对齐。
DEFAULT_ZIP_COMPRESS_LEVEL = 6


def atomic_write_bytes(target: Path, data: bytes) -> None:
    """在目标同目录写入唯一临时文件并 flush 后以 ``os.replace`` 原子落盘，异常时自动清理临时文件。"""
    target.parent.mkdir(parents=True, exist_ok=True)
    fd, tmp_name = tempfile.mkstemp(
        prefix=f".{target.name}.",
        suffix=".tmp",
        dir=str(target.parent),
    )
    tmp_path = Path(tmp_name)
    try:
        with os.fdopen(fd, "wb") as fh:
            fh.write(data)
            fh.flush()
        os.replace(str(tmp_path), str(target))
    except BaseException:
        tmp_path.unlink(missing_ok=True)
        raise


def atomic_write_text_lf(target: Path, text: str) -> None:
    """将换行符统一规范为 LF 并以 UTF-8 无 BOM 原子写入磁盘。"""
    normalized = text.replace("\r\n", "\n").replace("\r", "\n")
    atomic_write_bytes(target, normalized.encode("utf-8"))


def sha256_file(path: Path, chunk_size: int = 1 << 20) -> str:
    """流式计算文件的 64 位小写十六进制 SHA-256 摘要。"""
    digest = hashlib.sha256()
    with path.open("rb") as fh:
        for chunk in iter(lambda: fh.read(chunk_size), b""):
            digest.update(chunk)
    return digest.hexdigest().lower()


def measure_zip_deflate_size(
    path: Path,
    compress_level: int = DEFAULT_ZIP_COMPRESS_LEVEL,
) -> Tuple[int, int]:
    """返回 ``(raw_bytes, zip_deflate_bytes)``，与 Gradle/APK 资源包打包口径一致。"""
    raw_bytes = int(path.stat().st_size)
    buf = io.BytesIO()
    with zipfile.ZipFile(
        buf,
        mode="w",
        compression=zipfile.ZIP_DEFLATED,
        compresslevel=compress_level,
    ) as zf:
        zf.write(path, arcname=path.name)
        info = zf.getinfo(path.name)
        return raw_bytes, int(info.compress_size)


def paeth_predictor(a: int, b: int, c: int) -> int:
    """PNG 规范 Paeth 滤波器预测函数（RFC 2083）。"""
    p = a + b - c
    pa = abs(p - a)
    pb = abs(p - b)
    pc = abs(p - c)
    if pa <= pb and pa <= pc:
        return a
    if pb <= pc:
        return b
    return c


def png_chunk(chunk_type: bytes, data: bytes) -> bytes:
    """按 PNG 规范组装单个带长度头与 CRC-32 尾部的二进制块。"""
    crc = zlib.crc32(data, zlib.crc32(chunk_type)) & 0xFFFFFFFF
    return struct.pack(">I", len(data)) + chunk_type + data + struct.pack(">I", crc)


def sort_topo(items: Iterable[str], order_index: Dict[str, int]) -> List[str]:
    """按 ONNX 计算图拓扑序号去重排序，未在索引中的名称稳定排在末尾。"""
    return sorted({n for n in items if n}, key=lambda n: (order_index.get(n, 10**9), n))


def build_sequence_calib_reader(
    input_name: str,
    items: Sequence[Any],
    preprocess_fn: Callable[[Any], Any],
) -> Any:
    """构造通用顺序 ONNX Runtime 静态量化校准数据读取器（懒加载 ``onnxruntime``）。"""
    from onnxruntime.quantization import CalibrationDataReader  # type: ignore[import-not-found]

    class _SequenceCalibReader(CalibrationDataReader):
        def __init__(self) -> None:
            self._items = list(items)
            self._idx = 0

        def get_next(self) -> Optional[Dict[str, Any]]:
            if self._idx >= len(self._items):
                return None
            tensor = preprocess_fn(self._items[self._idx])
            self._idx += 1
            return {input_name: tensor}

        def rewind(self) -> None:
            self._idx = 0

    return _SequenceCalibReader()
