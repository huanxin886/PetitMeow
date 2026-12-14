#!/usr/bin/env python3
"""Pure-stdlib lossless RGB image container, PPM/PNG codec, bitmap font, and calibration chart.

Zero external dependencies so offline preview validation runs identically across
Windows pwsh -NoProfile, Linux CI, and host test environments.
"""

from __future__ import annotations

import hashlib
import struct
import zlib
from dataclasses import dataclass
from pathlib import Path
from typing import Callable, Dict, List, Optional, Sequence, Tuple

from .color_math import linear_blend_srgb_rgb, rgb_to_rec709_luma

RgbTuple = Tuple[int, int, int]
Rect = Tuple[int, int, int, int]  # (x, y, width, height)

# Deterministic 5x7 monochrome bitmap font (MSB = leftmost pixel of 5-bit row).
# Zero external font files, zero personal info, crisp 1px strokes for HUD tests.
_FONT_5X7: Dict[str, Tuple[int, ...]] = {
    "0": (0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E),
    "1": (0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E),
    "2": (0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F),
    "3": (0x1F, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0E),
    "4": (0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02),
    "5": (0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E),
    "6": (0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E),
    "7": (0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08),
    "8": (0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E),
    "9": (0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C),
    "A": (0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11),
    "B": (0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E),
    "C": (0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E),
    "D": (0x1C, 0x12, 0x11, 0x11, 0x11, 0x12, 0x1C),
    "E": (0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F),
    "F": (0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10),
    "G": (0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0F),
    "H": (0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11),
    "I": (0x0E, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E),
    "J": (0x07, 0x02, 0x02, 0x02, 0x02, 0x12, 0x0C),
    "K": (0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11),
    "L": (0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F),
    "M": (0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11),
    "N": (0x11, 0x19, 0x15, 0x13, 0x11, 0x11, 0x11),
    "O": (0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E),
    "P": (0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10),
    "Q": (0x0E, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0D),
    "R": (0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11),
    "S": (0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E),
    "T": (0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04),
    "U": (0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E),
    "V": (0x11, 0x11, 0x11, 0x11, 0x11, 0x0A, 0x04),
    "W": (0x11, 0x11, 0x11, 0x15, 0x15, 0x1B, 0x11),
    "X": (0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11),
    "Y": (0x11, 0x11, 0x0A, 0x04, 0x04, 0x04, 0x04),
    "Z": (0x1F, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1F),
    ":": (0x00, 0x04, 0x04, 0x00, 0x04, 0x04, 0x00),
    ".": (0x00, 0x00, 0x00, 0x00, 0x00, 0x0C, 0x0C),
    "-": (0x00, 0x00, 0x00, 0x1F, 0x00, 0x00, 0x00),
    "/": (0x01, 0x01, 0x02, 0x04, 0x08, 0x10, 0x10),
    "%": (0x19, 0x19, 0x02, 0x04, 0x08, 0x13, 0x13),
    " ": (0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00),
}


@dataclass(frozen=True)
class RgbImage:
    """Immutable 8-bit RGB image stored in row-major tightly packed RGB8 bytes."""

    width: int
    height: int
    pixels: bytes
    data_space: str = "srgb_full"

    def __post_init__(self) -> None:
        if self.width <= 0 or self.height <= 0:
            raise ValueError(f"Invalid image dimensions: {self.width}x{self.height}")
        expected_len = self.width * self.height * 3
        if len(self.pixels) != expected_len:
            raise ValueError(
                f"RGB8 byte length mismatch: got {len(self.pixels)}, expected {expected_len}"
            )

    @classmethod
    def solid(
        cls,
        width: int,
        height: int,
        rgb: RgbTuple,
        data_space: str = "srgb_full",
    ) -> "RgbImage":
        r, g, b = rgb
        return cls(width, height, bytes((r, g, b)) * (width * height), data_space=data_space)

    @classmethod
    def from_rgb_buffer(
        cls,
        width: int,
        height: int,
        buf: bytearray | bytes,
        data_space: str = "srgb_full",
    ) -> "RgbImage":
        return cls(width, height, bytes(buf), data_space=data_space)

    @classmethod
    def from_rgba_bytes(
        cls,
        width: int,
        height: int,
        rgba: bytes,
        data_space: str = "srgb_full",
    ) -> "RgbImage":
        expected = width * height * 4
        if len(rgba) != expected:
            raise ValueError(f"RGBA8 byte length mismatch: got {len(rgba)}, expected {expected}")
        out = bytearray(width * height * 3)
        out[0::3] = rgba[0::4]
        out[1::3] = rgba[1::4]
        out[2::3] = rgba[2::4]
        return cls(width, height, bytes(out), data_space=data_space)

    def to_mutable(self) -> bytearray:
        return bytearray(self.pixels)

    def pixel(self, x: int, y: int) -> RgbTuple:
        if x < 0 or x >= self.width or y < 0 or y >= self.height:
            raise IndexError(f"Pixel ({x}, {y}) out of bounds for {self.width}x{self.height}")
        idx = (y * self.width + x) * 3
        p = self.pixels
        return (p[idx], p[idx + 1], p[idx + 2])

    def crop(self, rect: Rect) -> "RgbImage":
        rx, ry, rw, rh = rect
        if rx < 0 or ry < 0 or rw <= 0 or rh <= 0 or rx + rw > self.width or ry + rh > self.height:
            raise ValueError(f"Crop rect {rect} out of bounds for {self.width}x{self.height}")
        out = bytearray(rw * rh * 3)
        src_stride = self.width * 3
        dst_stride = rw * 3
        for row in range(rh):
            src_off = (ry + row) * src_stride + rx * 3
            dst_off = row * dst_stride
            out[dst_off : dst_off + dst_stride] = self.pixels[src_off : src_off + dst_stride]
        return RgbImage(rw, rh, bytes(out), data_space=self.data_space)

    def content_sha256(self) -> str:
        return hashlib.sha256(self.pixels).hexdigest()

    def to_luma_grid(self) -> List[float]:
        """Convert image to flat Rec.709 luma array [0.0, 255.0]."""
        p = self.pixels
        return [
            rgb_to_rec709_luma(p[i], p[i + 1], p[i + 2])
            for i in range(0, len(p), 3)
        ]

    def map_pixels(
        self,
        fn: Callable[[int, int, int], RgbTuple],
        data_space: Optional[str] = None,
    ) -> "RgbImage":
        p = self.pixels
        out = bytearray(len(p))
        for i in range(0, len(p), 3):
            nr, ng, nb = fn(p[i], p[i + 1], p[i + 2])
            out[i] = nr
            out[i + 1] = ng
            out[i + 2] = nb
        return RgbImage(
            self.width,
            self.height,
            bytes(out),
            data_space=data_space if data_space is not None else self.data_space,
        )


def set_pixel(buf: bytearray, width: int, height: int, x: int, y: int, rgb: RgbTuple) -> None:
    if 0 <= x < width and 0 <= y < height:
        idx = (y * width + x) * 3
        buf[idx] = rgb[0]
        buf[idx + 1] = rgb[1]
        buf[idx + 2] = rgb[2]


def fill_rect(
    buf: bytearray,
    width: int,
    height: int,
    rect: Rect,
    rgb: RgbTuple,
) -> None:
    rx, ry, rw, rh = rect
    x0 = max(0, rx)
    y0 = max(0, ry)
    x1 = min(width, rx + rw)
    y1 = min(height, ry + rh)
    if x0 >= x1 or y0 >= y1:
        return
    row_bytes = bytes((rgb[0], rgb[1], rgb[2])) * (x1 - x0)
    span = (x1 - x0) * 3
    for y in range(y0, y1):
        off = (y * width + x0) * 3
        buf[off : off + span] = row_bytes


def blend_rect_linear(
    buf: bytearray,
    width: int,
    height: int,
    rect: Rect,
    overlay_rgb: RgbTuple,
    alpha: float,
) -> None:
    """Alpha-composite a translucent overlay rectangle in linear sRGB space."""
    rx, ry, rw, rh = rect
    x0 = max(0, rx)
    y0 = max(0, ry)
    x1 = min(width, rx + rw)
    y1 = min(height, ry + rh)
    for y in range(y0, y1):
        row_off = y * width * 3
        for x in range(x0, x1):
            idx = row_off + x * 3
            bg = (buf[idx], buf[idx + 1], buf[idx + 2])
            nr, ng, nb = linear_blend_srgb_rgb(bg, overlay_rgb, alpha)
            buf[idx] = nr
            buf[idx + 1] = ng
            buf[idx + 2] = nb


def draw_text(
    buf: bytearray,
    width: int,
    height: int,
    x: int,
    y: int,
    text: str,
    fg_rgb: RgbTuple,
    bg_rgb: Optional[RgbTuple] = None,
    scale: int = 1,
) -> Rect:
    """Render deterministic 5x7 bitmap text and return its tight bounding rect."""
    scale = max(1, int(scale))
    text_u = text.upper()
    char_adv = 6 * scale
    total_w = max(0, len(text_u) * char_adv - scale)
    total_h = 7 * scale
    if bg_rgb is not None and total_w > 0:
        fill_rect(buf, width, height, (x - scale, y - scale, total_w + 2 * scale, total_h + 2 * scale), bg_rgb)

    cursor_x = x
    for ch in text_u:
        glyph = _FONT_5X7.get(ch, _FONT_5X7[" "])
        for row_idx, bits in enumerate(glyph):
            for col_idx in range(5):
                if bits & (1 << (4 - col_idx)):
                    px = cursor_x + col_idx * scale
                    py = y + row_idx * scale
                    if scale == 1:
                        set_pixel(buf, width, height, px, py, fg_rgb)
                    else:
                        fill_rect(buf, width, height, (px, py, scale, scale), fg_rgb)
        cursor_x += char_adv
    return (x, y, total_w, total_h)


# --- Lossless PPM (P6) and PNG (8-bit RGB/RGBA) codecs ---

def save_ppm(image: RgbImage, path: Path) -> None:
    header = f"P6\n{image.width} {image.height}\n255\n".encode("ascii")
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(header + image.pixels)


def load_ppm(path: Path, data_space: str = "srgb_full") -> RgbImage:
    raw = path.read_bytes()
    idx = 0
    n = len(raw)

    def _next_token() -> bytes:
        nonlocal idx
        while idx < n:
            b = raw[idx]
            if b in (9, 10, 13, 32):
                idx += 1
            elif b == 35:  # '#' comment line
                while idx < n and raw[idx] != 10:
                    idx += 1
            else:
                break
        start = idx
        while idx < n and raw[idx] not in (9, 10, 13, 32, 35):
            idx += 1
        return raw[start:idx]

    magic = _next_token()
    if magic != b"P6":
        raise ValueError(f"Unsupported PPM magic in {path.name}: {magic!r}")
    width = int(_next_token())
    height = int(_next_token())
    maxval = int(_next_token())
    if maxval != 255:
        raise ValueError(f"Unsupported PPM maxval {maxval} (expected 255)")
    if idx >= n or raw[idx] not in (9, 10, 13, 32):
        raise ValueError("Malformed PPM header separator")
    idx += 1
    pixels = raw[idx : idx + width * height * 3]
    return RgbImage(width, height, pixels, data_space=data_space)


def _png_chunk(chunk_type: bytes, data: bytes) -> bytes:
    crc = zlib.crc32(chunk_type + data) & 0xFFFFFFFF
    return struct.pack(">I", len(data)) + chunk_type + data + struct.pack(">I", crc)


def save_png(image: RgbImage, path: Path) -> None:
    """Write a lossless 8-bit RGB PNG (filter 0, zlib compressed)."""
    ihdr = struct.pack(">IIBBBBB", image.width, image.height, 8, 2, 0, 0, 0)
    stride = image.width * 3
    raw_rows = bytearray((stride + 1) * image.height)
    for y in range(image.height):
        dst_off = y * (stride + 1)
        src_off = y * stride
        raw_rows[dst_off] = 0
        raw_rows[dst_off + 1 : dst_off + 1 + stride] = image.pixels[src_off : src_off + stride]
    idat = zlib.compress(bytes(raw_rows), level=6)
    png_bytes = (
        b"\x89PNG\r\n\x1a\n"
        + _png_chunk(b"IHDR", ihdr)
        + _png_chunk(b"IDAT", idat)
        + _png_chunk(b"IEND", b"")
    )
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(png_bytes)


def _paeth_predictor(a: int, b: int, c: int) -> int:
    p = a + b - c
    pa = abs(p - a)
    pb = abs(p - b)
    pc = abs(p - c)
    if pa <= pb and pa <= pc:
        return a
    if pb <= pc:
        return b
    return c


def load_png(path: Path, data_space: str = "srgb_full") -> RgbImage:
    """Decode a non-interlaced 8-bit RGB (type 2) or RGBA (type 6) PNG."""
    raw = path.read_bytes()
    if len(raw) < 8 or raw[:8] != b"\x89PNG\r\n\x1a\n":
        raise ValueError(f"Invalid PNG signature in {path.name}")

    pos = 8
    width = height = bit_depth = color_type = interlace = -1
    idat_parts: List[bytes] = []
    while pos + 8 <= len(raw):
        length, ctype = struct.unpack(">I4s", raw[pos : pos + 8])
        pos += 8
        cdata = raw[pos : pos + length]
        pos += length
        if pos + 4 > len(raw):
            raise ValueError("Truncated PNG chunk CRC")
        (crc_got,) = struct.unpack(">I", raw[pos : pos + 4])
        pos += 4
        if (zlib.crc32(ctype + cdata) & 0xFFFFFFFF) != crc_got:
            raise ValueError(f"CRC mismatch in PNG chunk {ctype!r}")
        if ctype == b"IHDR":
            width, height, bit_depth, color_type, comp, filt, interlace = struct.unpack(
                ">IIBBBBB", cdata
            )
            if comp != 0 or filt != 0:
                raise ValueError(f"Unsupported PNG compression/filter: {comp}/{filt}")
        elif ctype == b"IDAT":
            idat_parts.append(cdata)
        elif ctype == b"IEND":
            break

    if width <= 0 or height <= 0:
        raise ValueError("PNG missing valid IHDR chunk")
    if bit_depth != 8 or color_type not in (2, 6) or interlace != 0:
        raise ValueError(
            f"Unsupported PNG format (bit_depth={bit_depth}, color_type={color_type}, "
            f"interlace={interlace}); only non-interlaced 8-bit RGB/RGBA supported"
        )

    bpp = 3 if color_type == 2 else 4
    stride = width * bpp
    decompressed = zlib.decompress(b"".join(idat_parts))
    expected_len = height * (stride + 1)
    if len(decompressed) != expected_len:
        raise ValueError(
            f"PNG decompressed length mismatch: got {len(decompressed)}, expected {expected_len}"
        )

    decoded = bytearray(height * stride)
    for y in range(height):
        src_row_start = y * (stride + 1)
        ftype = decompressed[src_row_start]
        src_row = decompressed[src_row_start + 1 : src_row_start + 1 + stride]
        dst_off = y * stride
        prev_off = (y - 1) * stride
        if ftype == 0:
            decoded[dst_off : dst_off + stride] = src_row
        elif ftype == 1:
            for i in range(stride):
                left = decoded[dst_off + i - bpp] if i >= bpp else 0
                decoded[dst_off + i] = (src_row[i] + left) & 0xFF
        elif ftype == 2:
            for i in range(stride):
                up = decoded[prev_off + i] if y > 0 else 0
                decoded[dst_off + i] = (src_row[i] + up) & 0xFF
        elif ftype == 3:
            for i in range(stride):
                left = decoded[dst_off + i - bpp] if i >= bpp else 0
                up = decoded[prev_off + i] if y > 0 else 0
                decoded[dst_off + i] = (src_row[i] + ((left + up) >> 1)) & 0xFF
        elif ftype == 4:
            for i in range(stride):
                left = decoded[dst_off + i - bpp] if i >= bpp else 0
                up = decoded[prev_off + i] if y > 0 else 0
                up_left = decoded[prev_off + i - bpp] if (y > 0 and i >= bpp) else 0
                decoded[dst_off + i] = (src_row[i] + _paeth_predictor(left, up, up_left)) & 0xFF
        else:
            raise ValueError(f"Unsupported PNG row filter type: {ftype}")

    if bpp == 3:
        return RgbImage(width, height, bytes(decoded), data_space=data_space)
    return RgbImage.from_rgba_bytes(width, height, bytes(decoded), data_space=data_space)


def load_image(path: Path, data_space: str = "srgb_full") -> RgbImage:
    suffix = path.suffix.lower()
    if suffix == ".png":
        return load_png(path, data_space=data_space)
    if suffix == ".ppm":
        return load_ppm(path, data_space=data_space)
    raise ValueError(f"Unsupported image extension: {path.suffix} (supported: .png, .ppm)")


# --- Section 3.1 fixed calibration chart generator ---

DARK_LEVEL_CODES: Tuple[int, ...] = (0, 1, 2, 4, 8, 16)
BRIGHT_LEVEL_CODES: Tuple[int, ...] = (235, 247, 251, 253, 254, 255)
CALIBRATION_COLOR_PATCHES: Tuple[Tuple[str, RgbTuple], ...] = (
    ("red", (255, 0, 0)),
    ("green", (0, 255, 0)),
    ("blue", (0, 0, 255)),
    ("cyan", (0, 255, 255)),
    ("magenta", (255, 0, 255)),
    ("yellow", (255, 255, 0)),
    ("mid_gray", (128, 128, 128)),
    ("skin", (216, 168, 136)),
    ("grass", (72, 156, 64)),
    ("sky", (96, 168, 228)),
)


@dataclass(frozen=True)
class CalibrationChartLayout:
    """Exact coordinates of every section-3.1 diagnostic region in the chart."""

    width: int
    height: int
    gray_ramp_rect: Rect
    dark_step_rects: Tuple[Tuple[int, Rect], ...]
    bright_step_rects: Tuple[Tuple[int, Rect], ...]
    color_patch_rects: Tuple[Tuple[str, RgbTuple, Rect], ...]
    fine_lines_h_rect: Rect
    fine_lines_v_rect: Rect
    checkerboard_rect: Rect
    colored_text_rect: Rect
    translucent_button_rect: Rect


def generate_calibration_chart(
    width: int = 320,
    height: int = 180,
) -> Tuple[RgbImage, CalibrationChartLayout]:
    """Generate a deterministic, PII-free section 3.1 calibration chart.

    Includes: 0-255 full gray ramp, dark steps (0/1/2/4/8/16), bright steps
    (235/247/251/253/254/255), RGB/CMY + natural patches, 1px H/V lines,
    1px checkerboard, colored fine text, and a linear-blended translucent button.
    """
    if width < 280 or height < 160:
        raise ValueError(f"Calibration chart requires at least 280x160, got {width}x{height}")

    buf = bytearray(bytes((24, 26, 30)) * (width * height))

    # 1) Full 0..255 grayscale ramp (exact 256 columns).
    ramp_x = (width - 256) // 2
    ramp_y = 8
    ramp_h = 18
    for dx in range(256):
        fill_rect(buf, width, height, (ramp_x + dx, ramp_y, 1, ramp_h), (dx, dx, dx))
    gray_ramp_rect = (ramp_x, ramp_y, 256, ramp_h)

    # 2) Dark steps (0, 1, 2, 4, 8, 16) and bright steps (235, 247, 251, 253, 254, 255).
    step_y = 32
    step_h = 20
    step_w = 18
    step_gap = 4
    dark_rects: List[Tuple[int, Rect]] = []
    cx = 12
    for code in DARK_LEVEL_CODES:
        r = (cx, step_y, step_w, step_h)
        fill_rect(buf, width, height, r, (code, code, code))
        dark_rects.append((code, r))
        cx += step_w + step_gap

    bright_rects: List[Tuple[int, Rect]] = []
    cx = width - 12 - len(BRIGHT_LEVEL_CODES) * step_w - (len(BRIGHT_LEVEL_CODES) - 1) * step_gap
    for code in BRIGHT_LEVEL_CODES:
        r = (cx, step_y, step_w, step_h)
        fill_rect(buf, width, height, r, (code, code, code))
        bright_rects.append((code, r))
        cx += step_w + step_gap

    # 3) RGB, CMY, neutral gray, skin, grass, and sky patches.
    patch_y = 60
    patch_h = 24
    patch_w = 24
    patch_gap = 5
    patch_start_x = (width - (len(CALIBRATION_COLOR_PATCHES) * patch_w + (len(CALIBRATION_COLOR_PATCHES) - 1) * patch_gap)) // 2
    patch_rects: List[Tuple[str, RgbTuple, Rect]] = []
    for idx, (name, rgb) in enumerate(CALIBRATION_COLOR_PATCHES):
        px = patch_start_x + idx * (patch_w + patch_gap)
        r = (px, patch_y, patch_w, patch_h)
        fill_rect(buf, width, height, r, rgb)
        patch_rects.append((name, rgb, r))

    # 4) 1px horizontal lines, 1px vertical lines, 1px checkerboard.
    pat_y = 92
    pat_h = 32
    pat_w = 48
    h_rect = (12, pat_y, pat_w, pat_h)
    for row in range(pat_h):
        c = (255, 255, 255) if (row % 2 == 0) else (0, 0, 0)
        fill_rect(buf, width, height, (h_rect[0], pat_y + row, pat_w, 1), c)

    v_rect = (68, pat_y, pat_w, pat_h)
    for col in range(pat_w):
        c = (255, 255, 255) if (col % 2 == 0) else (0, 0, 0)
        fill_rect(buf, width, height, (v_rect[0] + col, pat_y, 1, pat_h), c)

    cb_rect = (124, pat_y, pat_w, pat_h)
    for row in range(pat_h):
        for col in range(pat_w):
            c = (255, 255, 255) if ((row + col) % 2 == 0) else (0, 0, 0)
            set_pixel(buf, width, height, cb_rect[0] + col, cb_rect[1] + row, c)

    # 5) Colored fine text (1px stroke 5x7 font on clean dark background).
    txt_rect = (180, pat_y, 128, pat_h)
    fill_rect(buf, width, height, txt_rect, (12, 14, 18))
    draw_text(buf, width, height, txt_rect[0] + 4, txt_rect[1] + 4, "FPS 30.0 01:23", (255, 255, 255))
    draw_text(buf, width, height, txt_rect[0] + 4, txt_rect[1] + 14, "RGB 255 CMY 128", (255, 224, 64))
    draw_text(buf, width, height, txt_rect[0] + 4, txt_rect[1] + 24, "HUD OK 98.5%", (80, 240, 255))

    # 6) Translucent button over striped background (linear sRGB alpha blend).
    btn_bg_rect = (12, 132, width - 24, 38)
    for col in range(btn_bg_rect[2]):
        stripe = (40, 92, 148) if ((col // 8) % 2 == 0) else (168, 120, 64)
        fill_rect(buf, width, height, (btn_bg_rect[0] + col, btn_bg_rect[1], 1, btn_bg_rect[3]), stripe)

    btn_rect = (width // 2 - 64, 138, 128, 26)
    blend_rect_linear(buf, width, height, btn_rect, (240, 244, 255), alpha=0.35)
    # 1px crisp border
    fill_rect(buf, width, height, (btn_rect[0], btn_rect[1], btn_rect[2], 1), (245, 248, 255))
    fill_rect(buf, width, height, (btn_rect[0], btn_rect[1] + btn_rect[3] - 1, btn_rect[2], 1), (245, 248, 255))
    fill_rect(buf, width, height, (btn_rect[0], btn_rect[1], 1, btn_rect[3]), (245, 248, 255))
    fill_rect(buf, width, height, (btn_rect[0] + btn_rect[2] - 1, btn_rect[1], 1, btn_rect[3]), (245, 248, 255))
    draw_text(buf, width, height, btn_rect[0] + 18, btn_rect[1] + 9, "MODE:OFF 60HZ", (255, 255, 255))

    layout = CalibrationChartLayout(
        width=width,
        height=height,
        gray_ramp_rect=gray_ramp_rect,
        dark_step_rects=tuple(dark_rects),
        bright_step_rects=tuple(bright_rects),
        color_patch_rects=tuple(patch_rects),
        fine_lines_h_rect=h_rect,
        fine_lines_v_rect=v_rect,
        checkerboard_rect=cb_rect,
        colored_text_rect=txt_rect,
        translucent_button_rect=btn_rect,
    )
    return RgbImage(width, height, bytes(buf), data_space="srgb_full"), layout
