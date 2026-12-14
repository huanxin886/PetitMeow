#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""视觉识别模板 A 档纯数学无损 PNG 优化器与 png_loader.cpp 兼容性门禁。

默认作用域仅限 resource/resource/image/**/*.png（720P）与
resource/resource_1080p/image/**/*.png（1080P），不触碰 icon.png 与 manifest.json。

核心不变量（严格对齐 agent/src/png_loader.cpp）：
  1. 仅保留 IHDR / PLTE / tRNS / IDAT / IEND，剥离所有辅助元数据块。
  2. 严禁 Adam7 隔行扫描（interlace == 0），compression == 0 且 filter_method == 0。
  3. 位深与颜色类型仅限 png_loader.cpp 白名单：8-bit {0,2,3,4,6} 或 1/2/4-bit {0,3}。
  4. 严禁改变 C++ 解码输出通道语义：
     - Gray (0) 保持 1 通道（绝不转 PLTE）；
     - RGB (2) / 无 tRNS 的 PLTE (3) 保持 3 通道（绝不附带 tRNS，绝不降为 Gray）；
     - RGBA (6) / 含 tRNS 的 PLTE (3) 保持 4 通道（全不透明 RGBA 转 PLTE 时保留 1 字节 tRNS=0xFF）；
     - Gray+Alpha (4) 保持 color_type=4（兼容 C++ 4 通道与 Pillow LA）。
  5. 强制门禁：逐像素 diff == 0、通道数一致、无隔行扫描、仅在体积严格变小时落盘。
"""

from __future__ import annotations

import argparse
import io
import math
import os
import struct
import sys
import tempfile
import zlib
from collections import Counter
from dataclasses import dataclass
from pathlib import Path
from typing import Iterable, Sequence

try:
    import numpy as _np  # type: ignore[import-not-found]
    HAS_NUMPY = True
except ImportError:
    _np, HAS_NUMPY = None, False

try:
    from PIL import Image as _PilImage  # type: ignore[import-not-found]
    HAS_PIL = True
except ImportError:
    _PilImage, HAS_PIL = None, False

PNG_SIGNATURE = b"\x89PNG\r\n\x1a\n"
ALLOWED_CHUNKS = frozenset({b"IHDR", b"PLTE", b"tRNS", b"IDAT", b"IEND"})
MAX_PNG_DIM = 8192
MAX_RAW_INFLATED_BYTES = 256 * 1024 * 1024
REPO_ROOT = Path(__file__).resolve().parent.parent
DEFAULT_TEMPLATE_DIRS = (Path("resource/resource/image"), Path("resource/resource_1080p/image"))

# 全部为 RFC 1950/1951 标准 DEFLATE 策略，与 png_loader.cpp 内置解压器完全兼容。
_ZLIB_STRATEGIES = tuple(
    (name, getattr(zlib, attr))
    for name, attr in (("default", "Z_DEFAULT_STRATEGY"), ("filtered", "Z_FILTERED"), ("rle", "Z_RLE"), ("fixed", "Z_FIXED"))
    if hasattr(zlib, attr)
)
# 1/2/4-bit 灰度采样映射对齐 agent/src/png_loader.cpp:600 的 (sample * 255) // max_sample。
_GRAY_EXACT_MAPS = {1: {0: 0, 255: 1}, 2: {0: 0, 85: 1, 170: 2, 255: 3}, 4: {i * 17: i for i in range(16)}}
_SRC_CHANNELS = {0: 1, 2: 3, 3: 1, 4: 2, 6: 4}


class PngCompatibilityError(ValueError):
    """PNG 违反规范或 agent/src/png_loader.cpp 解码约束。"""


@dataclass(frozen=True)
class PngInfo:
    width: int
    height: int
    bit_depth: int
    color_type: int
    compression: int
    filter_method: int
    interlace: int
    output_channels: int
    has_plte: bool
    plte_entries: int
    has_trns: bool
    trns_len: int
    chunk_types: tuple[bytes, ...]
    ancillary_chunks: tuple[bytes, ...]


@dataclass(frozen=True)
class DecodedImage:
    width: int
    height: int
    channels: int
    pixels: bytes  # 1ch=L, 3ch=RGB, 4ch=RGBA（与 png_loader.cpp 的 BGR/BGRA 通道序对称等价）
    raw_la: bytes | None  # 仅 color_type=4 时保留原始 2 字节交错 Gray+Alpha
    info: PngInfo


@dataclass(frozen=True)
class OptimizationResult:
    path: Path
    original_size: int
    optimized_size: int
    changed: bool
    would_change: bool
    strategy: str
    orig_info: PngInfo | None
    opt_info: PngInfo | None
    error: str | None = None

    @property
    def saved_bytes(self) -> int:
        return self.original_size - self.optimized_size


def _pack_chunk(chunk_type: bytes, data: bytes) -> bytes:
    crc = zlib.crc32(data, zlib.crc32(chunk_type)) & 0xFFFFFFFF
    return struct.pack(">I", len(data)) + chunk_type + data + struct.pack(">I", crc)


def _paeth_predictor(a: int, b: int, c: int) -> int:
    p = a + b - c
    pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
    if pa <= pb and pa <= pc:
        return a
    return b if pb <= pc else c


def parse_png_chunks(data: bytes) -> list[tuple[bytes, bytes]]:
    """严格解析 PNG chunk 序列，校验签名、边界、CRC-32 与 IHDR/IEND 位置。"""
    if len(data) < 33:
        raise PngCompatibilityError("PNG 数据长度不足 33 字节")
    if data[:8] != PNG_SIGNATURE:
        raise PngCompatibilityError("PNG 魔数签名无效")

    chunks: list[tuple[bytes, bytes]] = []
    pos, total = 8, len(data)
    while pos < total:
        if pos + 12 > total:
            raise PngCompatibilityError("PNG chunk 头截断")
        chunk_len = struct.unpack_from(">I", data, pos)[0]
        chunk_type = data[pos + 4 : pos + 8]
        pos += 8
        if chunk_len > total - pos - 4:
            raise PngCompatibilityError(f"PNG chunk {chunk_type!r} 长度越界")
        payload = data[pos : pos + chunk_len]
        expected_crc = struct.unpack_from(">I", data, pos + chunk_len)[0]
        if (zlib.crc32(payload, zlib.crc32(chunk_type)) & 0xFFFFFFFF) != expected_crc:
            raise PngCompatibilityError(f"PNG chunk {chunk_type!r} CRC-32 校验失败")
        chunks.append((chunk_type, payload))
        pos += chunk_len + 4
        if chunk_type == b"IEND":
            if pos != total:
                raise PngCompatibilityError("PNG IEND 之后存在多余尾字节")
            break

    if not chunks or chunks[0][0] != b"IHDR":
        raise PngCompatibilityError("PNG 首块必须为 IHDR")
    if chunks[-1][0] != b"IEND" or chunks[-1][1]:
        raise PngCompatibilityError("PNG 缺少合法 IEND 终止块")
    return chunks


def _validate_chunks(
    chunks: Sequence[tuple[bytes, bytes]], *, strict_chunks: bool
) -> tuple[PngInfo, bytes, bytes, bytes]:
    ihdr_seen = False
    width = height = bit_depth = color_type = compression = filter_method = interlace = 0
    palette = trns = b""
    idat_parts: list[bytes] = []
    ancillary: list[bytes] = []

    for ct, payload in chunks:
        if ct == b"IHDR":
            if ihdr_seen or len(payload) != 13:
                raise PngCompatibilityError("PNG IHDR 块重复或长度非 13 字节")
            width, height, bit_depth, color_type, compression, filter_method, interlace = struct.unpack(">IIBBBBB", payload)
            ihdr_seen = True
        elif ct == b"PLTE":
            if not payload or len(payload) % 3 != 0 or len(payload) > 768:
                raise PngCompatibilityError("PNG PLTE 调色板长度非法")
            palette = payload
        elif ct == b"tRNS":
            trns = payload
        elif ct == b"IDAT":
            idat_parts.append(payload)
        elif ct != b"IEND":
            ancillary.append(ct)
            if strict_chunks:
                raise PngCompatibilityError(f"存在非允许辅助 chunk: {ct.decode('latin1')}")

    if not idat_parts:
        raise PngCompatibilityError("PNG 缺少 IDAT 块")
    if not (0 < width <= MAX_PNG_DIM and 0 < height <= MAX_PNG_DIM):
        raise PngCompatibilityError(f"PNG 尺寸非法或超限: {width}x{height}")
    if compression != 0 or filter_method != 0:
        raise PngCompatibilityError(f"不支持的压缩/滤波方法: compression={compression}, filter={filter_method}")
    if interlace != 0:
        raise PngCompatibilityError(f"严禁 Adam7 隔行扫描: interlace={interlace}")
    if color_type not in _SRC_CHANNELS:
        raise PngCompatibilityError(f"不支持的颜色类型: color_type={color_type}")
    if bit_depth != 8 and not (color_type in (0, 3) and bit_depth in (1, 2, 4)):
        raise PngCompatibilityError(f"png_loader.cpp 不支持 color_type={color_type}, bit_depth={bit_depth}")
    if color_type == 3 and not palette:
        raise PngCompatibilityError("索引色 PNG (color_type=3) 缺少 PLTE 块")
    if strict_chunks and color_type != 3 and palette:
        raise PngCompatibilityError(f"非索引色 color_type={color_type} 不应残留 PLTE 块")
    # png_loader.cpp 仅在 color_type=3 时读取 tRNS，color_type=0/2 含 tRNS 会导致语义分歧。
    if trns and color_type != 3:
        raise PngCompatibilityError(f"color_type={color_type} 含 tRNS 会与 png_loader.cpp 解码语义不一致")
    if color_type == 3 and len(trns) > len(palette) // 3:
        raise PngCompatibilityError("tRNS 条目数超过 PLTE 调色板长度")

    out_c = 1 if color_type == 0 else (3 if color_type == 2 else (4 if color_type in (4, 6) else (4 if trns else 3)))
    info = PngInfo(
        width, height, bit_depth, color_type, compression, filter_method, interlace, out_c,
        bool(palette), len(palette) // 3, bool(trns), len(trns),
        tuple(ct for ct, _ in chunks), tuple(ancillary),
    )
    return info, palette, trns, b"".join(idat_parts)


def inspect_png(data: bytes, *, strict_chunks: bool = False) -> PngInfo:
    """校验 PNG 头部与 chunk 约束并返回元数据。"""
    info, _, _, _ = _validate_chunks(parse_png_chunks(data), strict_chunks=strict_chunks)
    return info


def _decompress_idat(idat: bytes, expected_raw: int) -> bytes:
    """按 agent/src/png_loader.cpp:209-225 校验 RFC 1950 zlib 头并解压 IDAT。"""
    if len(idat) < 6:
        raise PngCompatibilityError("zlib 数据头过短")
    cmf, flg = idat[0], idat[1]
    if (cmf & 0x0F) != 8 or (cmf >> 4) > 7:
        raise PngCompatibilityError("不支持的 zlib 压缩方式或窗口尺寸")
    if ((cmf << 8) | flg) % 31 != 0:
        raise PngCompatibilityError("zlib FCHECK 校验失败")
    if (flg & 0x20) != 0:
        raise PngCompatibilityError("png_loader.cpp 不支持 zlib 预设字典 FDICT")
    if expected_raw > MAX_RAW_INFLATED_BYTES:
        raise PngCompatibilityError("PNG 解压尺寸超过安全上限")
    try:
        raw = zlib.decompress(idat)
    except zlib.error as exc:
        raise PngCompatibilityError(f"zlib 解压失败: {exc}") from exc
    if len(raw) != expected_raw:
        raise PngCompatibilityError(f"PNG 解压字节数异常: actual={len(raw)}, expected={expected_raw}")
    return raw


def _unfilter_scanlines(raw: bytes, height: int, stride: int, bpp: int) -> bytes:
    """逆向还原 5 种 PNG 行滤波（对齐 agent/src/png_loader.cpp:559-583）。"""
    recon = bytearray(height * stride)
    prev_off = -1
    row_len = stride + 1

    for y in range(height):
        src_off = y * row_len
        ftype = raw[src_off]
        dst_off = y * stride
        if ftype == 0:
            recon[dst_off : dst_off + stride] = raw[src_off + 1 : src_off + row_len]
        elif ftype == 1:
            for x in range(stride):
                a = recon[dst_off + x - bpp] if x >= bpp else 0
                recon[dst_off + x] = (raw[src_off + 1 + x] + a) & 0xFF
        elif ftype == 2:
            if prev_off >= 0:
                for x in range(stride):
                    recon[dst_off + x] = (raw[src_off + 1 + x] + recon[prev_off + x]) & 0xFF
            else:
                recon[dst_off : dst_off + stride] = raw[src_off + 1 : src_off + row_len]
        elif ftype == 3:
            for x in range(stride):
                a = recon[dst_off + x - bpp] if x >= bpp else 0
                b = recon[prev_off + x] if prev_off >= 0 else 0
                recon[dst_off + x] = (raw[src_off + 1 + x] + ((a + b) >> 1)) & 0xFF
        elif ftype == 4:
            for x in range(stride):
                a = recon[dst_off + x - bpp] if x >= bpp else 0
                b = recon[prev_off + x] if prev_off >= 0 else 0
                c = recon[prev_off + x - bpp] if (prev_off >= 0 and x >= bpp) else 0
                recon[dst_off + x] = (raw[src_off + 1 + x] + _paeth_predictor(a, b, c)) & 0xFF
        else:
            raise PngCompatibilityError(f"PNG 包含未知行滤波类型: {ftype}")
        prev_off = dst_off
    return bytes(recon)


def _unpack_subbyte(recon: bytes, width: int, height: int, stride: int, bit_depth: int) -> list[int]:
    mask = (1 << bit_depth) - 1
    out: list[int] = []
    for y in range(height):
        row_off = y * stride
        for x in range(width):
            bit_pos = x * bit_depth
            shift = 8 - bit_depth - (bit_pos & 7)
            out.append((recon[row_off + (bit_pos >> 3)] >> shift) & mask)
    return out


def decode_png_for_loader(data: bytes, *, strict_chunks: bool = False) -> DecodedImage:
    """按 agent/src/png_loader.cpp 精确语义解码 PNG，返回规范化像素与元数据。"""
    info, palette, trns, idat = _validate_chunks(parse_png_chunks(data), strict_chunks=strict_chunks)
    src_c = _SRC_CHANNELS[info.color_type]
    stride = (info.width * src_c * info.bit_depth + 7) // 8
    bpp = max(1, (src_c * info.bit_depth) // 8)
    recon = _unfilter_scanlines(_decompress_idat(idat, info.height * (stride + 1)), info.height, stride, bpp)

    if info.color_type == 0:
        if info.bit_depth == 8:
            pixels = recon
        else:
            max_s = (1 << info.bit_depth) - 1
            pixels = bytes((s * 255) // max_s for s in _unpack_subbyte(recon, info.width, info.height, stride, info.bit_depth))
        return DecodedImage(info.width, info.height, 1, pixels, None, info)
    if info.color_type == 2:
        return DecodedImage(info.width, info.height, 3, recon, None, info)
    if info.color_type == 6:
        return DecodedImage(info.width, info.height, 4, recon, None, info)
    if info.color_type == 4:
        rgba = bytearray(info.width * info.height * 4)
        for i in range(info.width * info.height):
            g, a = recon[i * 2], recon[i * 2 + 1]
            rgba[i * 4 : i * 4 + 4] = bytes((g, g, g, a))
        return DecodedImage(info.width, info.height, 4, bytes(rgba), recon, info)

    # color_type == 3 (Indexed PLTE + 可选 tRNS)
    num_entries = len(palette) // 3
    has_alpha = bool(trns)
    out_c = 4 if has_alpha else 3
    indices: Iterable[int] = (
        recon if info.bit_depth == 8 else _unpack_subbyte(recon, info.width, info.height, stride, info.bit_depth)
    )
    out = bytearray(info.width * info.height * out_c)
    dst = 0
    for idx in indices:
        if idx >= num_entries:
            raise PngCompatibilityError(f"索引色 PNG 调色板下标越界: idx={idx}, entries={num_entries}")
        p_off = idx * 3
        out[dst : dst + 3] = palette[p_off : p_off + 3]
        if has_alpha:
            out[dst + 3] = trns[idx] if idx < len(trns) else 255
        dst += out_c
    return DecodedImage(info.width, info.height, out_c, bytes(out), None, info)


def _pack_subbyte(indices: Sequence[int], width: int, height: int, bit_depth: int) -> tuple[bytes, int]:
    """按 PNG MSB-first 位序打包 1/2/4-bit 行缓冲。"""
    stride = (width * bit_depth + 7) // 8
    mask = (1 << bit_depth) - 1
    out = bytearray(height * stride)
    for y in range(height):
        src_row, dst_row = y * width, y * stride
        for x in range(width):
            bit_pos = x * bit_depth
            shift = 8 - bit_depth - (bit_pos & 7)
            out[dst_row + (bit_pos >> 3)] |= (indices[src_row + x] & mask) << shift
    return bytes(out), stride


def _assemble_filtered(
    plane_bytes: Sequence[bytes], height: int, stride: int, strategy_choices: Sequence[tuple[str, Sequence[int]]],
) -> list[tuple[str, bytes]]:
    results: list[tuple[str, bytes]] = []
    seen: set[bytes] = set()
    for name, choices in strategy_choices:
        buf = bytearray(height * (stride + 1))
        for y, fidx in enumerate(choices):
            dst, src = y * (stride + 1), y * stride
            buf[dst] = fidx
            buf[dst + 1 : dst + 1 + stride] = plane_bytes[fidx][src : src + stride]
        raw = bytes(buf)
        if raw not in seen:
            seen.add(raw)
            results.append((name, raw))
    return results


def _filter_rows_numpy(scanlines: bytes, height: int, stride: int, bpp: int) -> list[tuple[str, bytes]]:
    arr = _np.frombuffer(scanlines, dtype=_np.uint8).reshape(height, stride).astype(_np.int16)
    a = _np.zeros_like(arr)
    if bpp < stride:
        a[:, bpp:] = arr[:, :-bpp]
    b = _np.zeros_like(arr)
    if height > 1:
        b[1:, :] = arr[:-1, :]
    c = _np.zeros_like(arr)
    if height > 1 and bpp < stride:
        c[1:, bpp:] = arr[:-1, :-bpp]

    p = a + b - c
    pa, pb, pc = _np.abs(p - a), _np.abs(p - b), _np.abs(p - c)
    pr = _np.where((pa <= pb) & (pa <= pc), a, _np.where(pb <= pc, b, c))
    planes = (
        arr.astype(_np.uint8), ((arr - a) & 0xFF).astype(_np.uint8), ((arr - b) & 0xFF).astype(_np.uint8),
        ((arr - ((a + b) >> 1)) & 0xFF).astype(_np.uint8), ((arr - pr) & 0xFF).astype(_np.uint8),
    )
    plane_bytes = [pl.tobytes() for pl in planes]
    choices: list[tuple[str, Sequence[int]]] = [(f"f{i}", [i] * height) for i in range(5)]
    ms = _np.stack([_np.minimum(pl.astype(_np.int32), 256 - pl.astype(_np.int32)).sum(axis=1) for pl in planes], axis=0)
    choices.append(("minsum", _np.argmin(ms, axis=0).tolist()))

    entropy_choices: list[int] = []
    bigram_choices: list[int] = []
    for y in range(height):
        best_ef, best_es = 0, float("inf")
        best_bf, best_bs = 0, stride + 1
        for fidx in range(5):
            row = planes[fidx][y]
            counts = _np.bincount(row, minlength=256)
            nz = counts[counts > 0].astype(_np.float64)
            es = float(-_np.sum(nz * _np.log2(nz)))
            if es < best_es:
                best_es, best_ef = es, fidx
            if stride >= 2:
                u16 = row.astype(_np.uint16)
                bs = int(_np.unique((u16[:-1] << 8) | u16[1:]).size)
                if bs < best_bs:
                    best_bs, best_bf = bs, fidx
        entropy_choices.append(best_ef)
        if stride >= 2:
            bigram_choices.append(best_bf)

    choices.append(("entropy", entropy_choices))
    if stride >= 2:
        choices.append(("bigrams", bigram_choices))
    return _assemble_filtered(plane_bytes, height, stride, choices)


def _filter_rows_pure(scanlines: bytes, height: int, stride: int, bpp: int) -> list[tuple[str, bytes]]:
    """无 numpy 时的纯标准库 PNG 行滤波实现，与 numpy 路径逐字节一致。"""
    zeros = bytes(stride)
    rows = [scanlines[y * stride : (y + 1) * stride] for y in range(height)]
    planes_buf = [bytearray(height * stride) for _ in range(5)]
    minsum_c, entropy_c, bigram_c = [], [], []

    for y, cur in enumerate(rows):
        prev = rows[y - 1] if y > 0 else zeros
        off = y * stride
        planes_buf[0][off : off + stride] = cur
        for x in range(stride):
            v = cur[x]
            a = cur[x - bpp] if x >= bpp else 0
            b = prev[x]
            c = prev[x - bpp] if x >= bpp else 0
            planes_buf[1][off + x] = (v - a) & 0xFF
            planes_buf[2][off + x] = (v - b) & 0xFF
            planes_buf[3][off + x] = (v - ((a + b) >> 1)) & 0xFF
            planes_buf[4][off + x] = (v - _paeth_predictor(a, b, c)) & 0xFF

        best_mf, best_ms = 0, 1 << 30
        best_ef, best_es = 0, float("inf")
        best_bf, best_bs = 0, stride + 1
        for fidx in range(5):
            r = planes_buf[fidx][off : off + stride]
            ms = sum(val if val < 128 else 256 - val for val in r)
            if ms < best_ms:
                best_ms, best_mf = ms, fidx
            es = -sum(cnt * math.log2(cnt) for cnt in Counter(r).values())
            if es < best_es:
                best_es, best_ef = es, fidx
            if stride >= 2:
                bs = len({(r[i] << 8) | r[i + 1] for i in range(stride - 1)})
                if bs < best_bs:
                    best_bs, best_bf = bs, fidx
        minsum_c.append(best_mf)
        entropy_c.append(best_ef)
        if stride >= 2:
            bigram_c.append(best_bf)

    choices: list[tuple[str, Sequence[int]]] = [(f"f{i}", [i] * height) for i in range(5)]
    choices.extend([("minsum", minsum_c), ("entropy", entropy_c)])
    if stride >= 2:
        choices.append(("bigrams", bigram_c))
    return _assemble_filtered([bytes(pb) for pb in planes_buf], height, stride, choices)


def _compress_best_idat(filtered_candidates: Sequence[tuple[str, bytes]]) -> tuple[str, bytes]:
    best_label = ""
    best_idat: bytes | None = None
    for fname, raw in filtered_candidates:
        for sname, strat in _ZLIB_STRATEGIES:
            comp = zlib.compressobj(level=9, method=zlib.DEFLATED, wbits=15, memLevel=9, strategy=strat)
            compressed = comp.compress(raw) + comp.flush()
            if best_idat is None or len(compressed) < len(best_idat):
                best_idat, best_label = compressed, f"{fname}/{sname}"
    assert best_idat is not None
    return best_label, best_idat


def encode_png_bytes(
    width: int, height: int, bit_depth: int, color_type: int, idat: bytes,
    *, plte: bytes | None = None, trns: bytes | None = None,
) -> bytes:
    """按严格最小块集合封装无隔行扫描 PNG 字节流。"""
    ihdr = struct.pack(">IIBBBBB", width, height, bit_depth, color_type, 0, 0, 0)
    parts = [PNG_SIGNATURE, _pack_chunk(b"IHDR", ihdr)]
    if plte is not None:
        parts.append(_pack_chunk(b"PLTE", plte))
    if trns is not None:
        parts.append(_pack_chunk(b"tRNS", trns))
    parts.extend((_pack_chunk(b"IDAT", idat), _pack_chunk(b"IEND", b"")))
    return b"".join(parts)


def _build_palette_candidates(
    decoded: DecodedImage,
) -> list[tuple[str, int, int, bytes, int, int, bytes, bytes | None]]:
    """仅对 <=256 色的 3/4 通道图构建无损 PLTE(+tRNS) 候选，严格保持通道数不变。"""
    if decoded.channels not in (3, 4) or decoded.info.color_type == 4:
        return []

    w, h, ch = decoded.width, decoded.height, decoded.channels
    px = decoded.pixels
    counts: dict[tuple[int, ...], int] = {}
    pixel_tuples: list[tuple[int, ...]] = []
    for i in range(0, w * h * ch, ch):
        t = tuple(px[i : i + ch])
        pixel_tuples.append(t)
        prev = counts.get(t)
        if prev is None:
            if len(counts) >= 256:
                return []
            counts[t] = 1
        else:
            counts[t] = prev + 1

    num_colors = len(counts)
    if num_colors == 0:
        return []

    def _luma(c: tuple[int, ...]) -> tuple[int, int, int, int]:
        return (299 * c[0] + 587 * c[1] + 114 * c[2], c[0], c[1], c[2])

    if ch == 3:
        freq_ord = sorted(counts, key=lambda c: (-counts[c], c))
        luma_ord = sorted(counts, key=_luma)
    else:
        # 半透明/全透明条目排在调色板前部，使 tRNS 可截断末尾连续 255；
        # 若全图均为 alpha==255，则保留 1 字节 tRNS=b"\xff" 确保 png_loader.cpp 输出 4 通道。
        trans = [c for c in counts if c[3] < 255]
        opaque = [c for c in counts if c[3] == 255]
        freq_ord = sorted(trans, key=lambda c: (-counts[c], c)) + sorted(opaque, key=lambda c: (-counts[c], c))
        luma_ord = sorted(trans, key=lambda c: (c[3], _luma(c))) + sorted(opaque, key=_luma)

    orderings = [("freq", freq_ord)]
    if luma_ord != freq_ord:
        orderings.append(("luma", luma_ord))

    min_bd = 1 if num_colors <= 2 else (2 if num_colors <= 4 else (4 if num_colors <= 16 else 8))
    bit_depths = [min_bd] if min_bd == 8 else [min_bd, 8]

    candidates: list[tuple[str, int, int, bytes, int, int, bytes, bytes | None]] = []
    for ord_name, pal_colors in orderings:
        idx_map = {c: i for i, c in enumerate(pal_colors)}
        plte = bytes(v for c in pal_colors for v in c[:3])
        if ch == 3:
            trns: bytes | None = None
        else:
            last_non_opaque = max((i for i, c in enumerate(pal_colors) if c[3] < 255), default=-1)
            trns = bytes(c[3] for c in pal_colors[: last_non_opaque + 1]) if last_non_opaque >= 0 else b"\xff"

        indices = [idx_map[t] for t in pixel_tuples]
        for bd in bit_depths:
            scanlines, stride = (bytes(indices), w) if bd == 8 else _pack_subbyte(indices, w, h, bd)
            candidates.append((f"plte{bd}b-{ord_name}", bd, 3, scanlines, stride, 1, plte, trns))
    return candidates


def _build_representations(decoded: DecodedImage) -> list[tuple[str, int, int, bytes, int, int, bytes | None, bytes | None]]:
    w, h = decoded.width, decoded.height
    if decoded.channels == 1:
        reps: list[tuple[str, int, int, bytes, int, int, bytes | None, bytes | None]] = [("gray8", 8, 0, decoded.pixels, w, 1, None, None)]
        uniq = set(decoded.pixels)
        for bd in (1, 2, 4):
            exact = _GRAY_EXACT_MAPS[bd]
            if uniq.issubset(exact):
                packed, stride = _pack_subbyte([exact[v] for v in decoded.pixels], w, h, bd)
                reps.append((f"gray{bd}b", bd, 0, packed, stride, 1, None, None))
                break
        return reps
    if decoded.info.color_type == 4:
        assert decoded.raw_la is not None
        return [("la8", 8, 4, decoded.raw_la, w * 2, 2, None, None)]
    if decoded.channels == 3:
        return [("rgb8", 8, 2, decoded.pixels, w * 3, 3, None, None), *_build_palette_candidates(decoded)]
    return [("rgba8", 8, 6, decoded.pixels, w * 4, 4, None, None), *_build_palette_candidates(decoded)]


def _strip_ancillary_verbatim(data: bytes) -> bytes:
    """保留原始 IDAT 仅剥离非必要辅助块与非索引色残留 PLTE。"""
    info, palette, trns, idat = _validate_chunks(parse_png_chunks(data), strict_chunks=False)
    return encode_png_bytes(
        info.width, info.height, info.bit_depth, info.color_type, idat,
        plte=palette if (info.color_type == 3 and info.has_plte) else None,
        trns=trns if info.has_trns else None,
    )


def _try_pillow_candidate(decoded: DecodedImage) -> bytes | None:
    if not HAS_PIL:
        return None
    w, h = decoded.width, decoded.height
    mode, raw_px = (
        ("L", decoded.pixels) if decoded.channels == 1 else
        (("LA", decoded.raw_la) if decoded.info.color_type == 4 else (("RGB" if decoded.channels == 3 else "RGBA"), decoded.pixels))
    )
    assert raw_px is not None
    buf = io.BytesIO()
    _PilImage.frombytes(mode, (w, h), raw_px).save(buf, format="PNG", optimize=True, compress_level=9)
    try:
        stripped = _strip_ancillary_verbatim(buf.getvalue())
        cand_info = inspect_png(stripped, strict_chunks=True)
    except PngCompatibilityError:
        return None
    if cand_info.output_channels != decoded.channels:
        return None
    if decoded.info.color_type == 4 and cand_info.color_type != 4:
        return None
    return stripped


def verify_optimized_png(orig_bytes: bytes, orig_decoded: DecodedImage, cand_bytes: bytes) -> PngInfo:
    """强制门禁：逐像素 diff==0、通道数一致、无隔行扫描、仅保留允许 chunk、体积严格不增。"""
    if len(cand_bytes) > len(orig_bytes):
        raise AssertionError(f"优化后体积异常增大: {len(cand_bytes)} > {len(orig_bytes)}")

    cand_dec = decode_png_for_loader(cand_bytes, strict_chunks=True)
    info = cand_dec.info
    if info.interlace != 0 or info.ancillary_chunks:
        raise AssertionError("输出违反无隔行或无辅助 chunk 约束")
    if (cand_dec.width, cand_dec.height) != (orig_decoded.width, orig_decoded.height):
        raise AssertionError("输出尺寸与原图不一致")
    if cand_dec.channels != orig_decoded.channels:
        raise AssertionError(f"输出通道数被改变: {orig_decoded.channels} -> {cand_dec.channels}")
    if cand_dec.pixels != orig_decoded.pixels:
        raise AssertionError("输出与原图逐像素 diff != 0")

    if HAS_PIL:
        with _PilImage.open(io.BytesIO(cand_bytes)) as im:
            if im.info.get("interlace", 0) != 0 or im.size != (orig_decoded.width, orig_decoded.height):
                raise AssertionError("Pillow 交叉校验尺寸或隔行扫描失败")
            if orig_decoded.channels == 1:
                if im.mode not in ("L", "1") or im.convert("L").tobytes() != orig_decoded.pixels:
                    raise AssertionError("Pillow 交叉校验灰度像素 diff != 0")
            elif orig_decoded.info.color_type == 4:
                if im.mode != "LA" or im.tobytes() != orig_decoded.raw_la:
                    raise AssertionError("Pillow 交叉校验 LA 像素 diff != 0")
            elif orig_decoded.channels == 3:
                if im.mode not in ("RGB", "P") or "transparency" in im.info or im.convert("RGB").tobytes() != orig_decoded.pixels:
                    raise AssertionError("Pillow 交叉校验 3 通道语义或像素失败")
            else:
                if (im.mode != "RGBA" and not (im.mode == "P" and "transparency" in im.info)) or im.convert("RGBA").tobytes() != orig_decoded.pixels:
                    raise AssertionError("Pillow 交叉校验 4 通道语义或像素失败")
    return info


def optimize_png_bytes(data: bytes) -> tuple[bytes, str, PngInfo, PngInfo]:
    """对单张 PNG 字节流执行 A 档无损搜索并通过强制门禁。"""
    orig_decoded = decode_png_for_loader(data, strict_chunks=False)
    orig_info = orig_decoded.info

    best_bytes, best_strategy = data, "original"
    stripped_orig = _strip_ancillary_verbatim(data)
    if len(stripped_orig) < len(best_bytes):
        best_bytes, best_strategy = stripped_orig, "strip-only"

    pil_cand = _try_pillow_candidate(orig_decoded)
    if pil_cand is not None and len(pil_cand) < len(best_bytes):
        best_bytes, best_strategy = pil_cand, "pil-opt"

    filter_fn = _filter_rows_numpy if HAS_NUMPY else _filter_rows_pure
    for rep_name, bd, ct, scanlines, stride, bpp, plte, trns in _build_representations(orig_decoded):
        idat_label, idat = _compress_best_idat(filter_fn(scanlines, orig_decoded.height, stride, bpp))
        cand = encode_png_bytes(orig_decoded.width, orig_decoded.height, bd, ct, idat, plte=plte, trns=trns)
        if len(cand) < len(best_bytes):
            best_bytes, best_strategy = cand, f"{rep_name}:{idat_label}"

    opt_info = verify_optimized_png(data, orig_decoded, best_bytes)
    return best_bytes, best_strategy, orig_info, opt_info


def _atomic_write_bytes(path: Path, data: bytes) -> None:
    fd, tmp_name = tempfile.mkstemp(prefix=f".{path.name}.", suffix=".tmp", dir=str(path.parent))
    tmp_path = Path(tmp_name)
    try:
        with os.fdopen(fd, "wb") as fp:
            fp.write(data)
        os.replace(tmp_path, path)
    except Exception:
        if tmp_path.exists():
            tmp_path.unlink()
        raise


def optimize_file(path: Path, *, dry_run: bool = False, check_only: bool = False) -> OptimizationResult:
    """优化或校验单个 PNG 文件。"""
    orig_bytes = path.read_bytes()
    try:
        best_bytes, strategy, orig_info, opt_info = optimize_png_bytes(orig_bytes)
    except (PngCompatibilityError, AssertionError) as exc:
        return OptimizationResult(path, len(orig_bytes), len(orig_bytes), False, False, "error", None, None, str(exc))

    would_change = len(best_bytes) < len(orig_bytes)
    changed = False
    if would_change and not dry_run and not check_only:
        _atomic_write_bytes(path, best_bytes)
        changed = True
    return OptimizationResult(path, len(orig_bytes), len(best_bytes), changed, would_change, strategy, orig_info, opt_info)


def collect_png_paths(paths: Sequence[str | Path] | None = None, *, repo_root: Path = REPO_ROOT) -> list[Path]:
    """收集目标 PNG 列表（默认仅扫描 720P 与 1080P image/ 模板，排除 icon.png）。"""
    roots = [Path(p) for p in paths] if paths else [repo_root / rel for rel in DEFAULT_TEMPLATE_DIRS]
    found: list[Path] = []
    seen: set[Path] = set()
    for item in roots:
        resolved = item if item.is_absolute() else (Path.cwd() / item)
        if not resolved.exists():
            raise FileNotFoundError(f"目标路径不存在: {item}")
        items = [resolved] if resolved.is_file() else sorted(resolved.rglob("*.png"))
        for png in items:
            key = png.resolve()
            if key not in seen:
                seen.add(key)
                found.append(key)
    return found


def _format_rel(path: Path, repo_root: Path) -> str:
    try:
        return path.resolve().relative_to(repo_root.resolve()).as_posix()
    except ValueError:
        return path.as_posix()


def build_arg_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description="PetitMeow 视觉识别模板 A 档纯数学无损 PNG 优化器与兼容性校验工具")
    parser.add_argument("--dry-run", action="store_true", help="仅在内存中测算无损优化与门禁校验，不写回磁盘")
    parser.add_argument("--check", action="store_true", help="校验模式：存在不兼容、残留辅助 chunk 或可继续无损压缩项时返回非零码")
    parser.add_argument("--paths", nargs="+", help="指定待处理的 PNG 文件或目录（默认处理 720P + 1080P image/ 全部模板）")
    parser.add_argument("-v", "--verbose", action="store_true", help="输出所有文件明细（包含未变化文件）")
    return parser


def main(argv: Sequence[str] | None = None) -> int:
    args = build_arg_parser().parse_args(argv)
    try:
        targets = collect_png_paths(args.paths)
    except FileNotFoundError as exc:
        print(f"[ERROR] {exc}", file=sys.stderr)
        return 2
    if not targets:
        print("[ERROR] 未找到任何 PNG 文件", file=sys.stderr)
        return 2

    results: list[OptimizationResult] = []
    for png_path in targets:
        res = optimize_file(png_path, dry_run=args.dry_run, check_only=args.check)
        results.append(res)
        rel = _format_rel(png_path, REPO_ROOT)
        if res.error:
            print(f"[FAIL] {rel}: {res.error}", file=sys.stderr)
        elif res.would_change or args.verbose:
            tag = "OPT" if res.changed else ("CAN-OPT" if res.would_change else "OK")
            pct = (res.saved_bytes / res.original_size * 100.0) if res.original_size else 0.0
            print(f"[{tag:7s}] {rel}: {res.original_size:,} B -> {res.optimized_size:,} B (-{res.saved_bytes:,} B / -{pct:.2f}%) [{res.strategy}]")

    errors = [r for r in results if r.error]
    reducible = [r for r in results if r.would_change]
    total_orig = sum(r.original_size for r in results)
    total_opt = sum(r.optimized_size for r in results)
    total_saved = total_orig - total_opt
    total_pct = (total_saved / total_orig * 100.0) if total_orig else 0.0
    mode_label = "check" if args.check else ("dry-run" if args.dry_run else "apply")
    print(f"[SUMMARY:{mode_label}] files={len(results)}, reducible={len(reducible)}, errors={len(errors)}, bytes={total_orig:,} -> {total_opt:,} (-{total_saved:,} B / -{total_pct:.2f}%)")

    if errors:
        return 1
    if args.check and reducible:
        print(f"[CHECK-FAIL] 仍有 {len(reducible)} 个 PNG 可继续无损压缩（可运行 python scripts/optimize_templates.py 优化）", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
