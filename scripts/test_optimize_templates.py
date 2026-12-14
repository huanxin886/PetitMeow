#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""scripts/optimize_templates.py 的离线单元测试。"""

from __future__ import annotations

import contextlib
import io
import struct
import sys
import tempfile
import unittest
import zlib
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import optimize_templates as mod


def _make_raw_png(
    width: int,
    height: int,
    bit_depth: int,
    color_type: int,
    raw_scanlines: bytes,
    *,
    interlace: int = 0,
    plte: bytes | None = None,
    trns: bytes | None = None,
    extra_chunks: list[tuple[bytes, bytes]] | None = None,
    compress_level: int = 1,
) -> bytes:
    ihdr = struct.pack(">IIBBBBB", width, height, bit_depth, color_type, 0, 0, interlace)
    parts = [mod.PNG_SIGNATURE, mod._pack_chunk(b"IHDR", ihdr)]
    if extra_chunks:
        for ctype, cdata in extra_chunks:
            parts.append(mod._pack_chunk(ctype, cdata))
    if plte is not None:
        parts.append(mod._pack_chunk(b"PLTE", plte))
    if trns is not None:
        parts.append(mod._pack_chunk(b"tRNS", trns))
    idat = zlib.compress(raw_scanlines, level=compress_level)
    parts.append(mod._pack_chunk(b"IDAT", idat))
    parts.append(mod._pack_chunk(b"IEND", b""))
    return b"".join(parts)


def _with_filter_zero(pixels: bytes, height: int, stride: int) -> bytes:
    out = bytearray(height * (stride + 1))
    for y in range(height):
        dst = y * (stride + 1)
        out[dst] = 0
        src = y * stride
        out[dst + 1 : dst + 1 + stride] = pixels[src : src + stride]
    return bytes(out)


class OptimizeTemplatesTest(unittest.TestCase):
    def test_rgb_lossless_and_plte_preserves_3_channels(self) -> None:
        w, h = 32, 24
        palette = [
            (255, 80, 40),
            (40, 180, 220),
            (20, 30, 40),
            (240, 235, 210),
            (120, 90, 200),
            (70, 190, 90),
        ]
        px = bytearray()
        for y in range(h):
            for x in range(w):
                r, g, b = palette[(x // 4 + y // 3) % len(palette)]
                px.extend((r, g, b))
        raw = _with_filter_zero(bytes(px), h, w * 3)
        orig = _make_raw_png(
            w,
            h,
            8,
            2,
            raw,
            extra_chunks=[(b"tEXt", b"Software\x00test-suite"), (b"pHYs", b"\x00\x00\x0b\x13\x00\x00\x0b\x13\x01")],
            compress_level=1,
        )

        opt, _, orig_info, opt_info = mod.optimize_png_bytes(orig)
        self.assertLess(len(opt), len(orig))
        self.assertEqual(orig_info.output_channels, 3)
        self.assertEqual(opt_info.output_channels, 3)
        self.assertEqual(opt_info.interlace, 0)
        self.assertEqual(opt_info.ancillary_chunks, ())
        self.assertFalse(opt_info.has_trns)
        self.assertEqual(opt_info.color_type, 3)

        decoded = mod.decode_png_for_loader(opt, strict_chunks=True)
        self.assertEqual(decoded.channels, 3)
        self.assertEqual(decoded.pixels, bytes(px))

        # 幂等性：再次优化不应继续修改或增大。
        opt2, strat2, _, _ = mod.optimize_png_bytes(opt)
        self.assertEqual(len(opt2), len(opt))
        self.assertEqual(strat2, "original")

    def test_rgb_all_gray_pixels_never_downgrades_to_1ch(self) -> None:
        w, h = 20, 16
        px = bytearray()
        for y in range(h):
            for x in range(w):
                v = ((x * 13 + y * 7) % 16) * 16
                px.extend((v, v, v))
        orig = _make_raw_png(w, h, 8, 2, _with_filter_zero(bytes(px), h, w * 3), compress_level=1)

        opt, _, _, opt_info = mod.optimize_png_bytes(orig)
        self.assertLessEqual(len(opt), len(orig))
        self.assertEqual(opt_info.output_channels, 3)
        self.assertIn(opt_info.color_type, (2, 3))
        self.assertFalse(opt_info.has_trns)
        decoded = mod.decode_png_for_loader(opt, strict_chunks=True)
        self.assertEqual(decoded.pixels, bytes(px))

    def test_rgba_semitransparent_alpha_preserves_4_channels_and_exact_pixels(self) -> None:
        # 场景 A：<=256 色的半透明 RGBA（含 alpha==0 区域内非零 RGB 脏像素，严格校验逐字节 0 误差）
        w, h = 28, 20
        colors = [
            (250, 120, 30, 0),    # 完全透明但 RGB 非零，必须保持原值
            (10, 20, 30, 0),      # 另一个 alpha==0 像素，同样不能合并吞掉
            (255, 240, 200, 64),
            (255, 220, 140, 128),
            (200, 160, 80, 210),
            (60, 45, 30, 255),
            (245, 245, 240, 255),
        ]
        px = bytearray()
        for y in range(h):
            for x in range(w):
                px.extend(colors[(x // 2 + y) % len(colors)])
        orig = _make_raw_png(w, h, 8, 6, _with_filter_zero(bytes(px), h, w * 4), compress_level=1)

        opt, _, _, opt_info = mod.optimize_png_bytes(orig)
        self.assertLess(len(opt), len(orig))
        self.assertEqual(opt_info.output_channels, 4)
        self.assertEqual(opt_info.interlace, 0)
        if opt_info.color_type == 3:
            self.assertTrue(opt_info.has_trns)
        decoded = mod.decode_png_for_loader(opt, strict_chunks=True)
        self.assertEqual(decoded.channels, 4)
        self.assertEqual(decoded.pixels, bytes(px))

        # 场景 B：>256 色半透明 RGBA，必须保持 color_type=6 且逐像素 diff==0
        w2, h2 = 32, 32
        px2 = bytearray()
        for y in range(h2):
            for x in range(w2):
                px2.extend(((x * 7) % 256, (y * 9) % 256, (x * 3 + y * 5) % 256, (x * 8) % 256))
        orig2 = _make_raw_png(w2, h2, 8, 6, _with_filter_zero(bytes(px2), h2, w2 * 4), compress_level=1)
        opt2, _, _, opt_info2 = mod.optimize_png_bytes(orig2)
        self.assertLessEqual(len(opt2), len(orig2))
        self.assertEqual(opt_info2.color_type, 6)
        self.assertEqual(opt_info2.output_channels, 4)
        self.assertEqual(mod.decode_png_for_loader(opt2, strict_chunks=True).pixels, bytes(px2))

    def test_rgba_all_opaque_keeps_4_channels_even_with_plte(self) -> None:
        w, h = 24, 24
        colors = [(10, 20, 30, 255), (200, 180, 160, 255), (80, 120, 240, 255)]
        px = bytearray()
        for y in range(h):
            for x in range(w):
                px.extend(colors[(x + y) % len(colors)])
        orig = _make_raw_png(w, h, 8, 6, _with_filter_zero(bytes(px), h, w * 4), compress_level=1)

        opt, _, _, opt_info = mod.optimize_png_bytes(orig)
        self.assertLess(len(opt), len(orig))
        self.assertEqual(opt_info.output_channels, 4)
        if opt_info.color_type == 3:
            self.assertTrue(opt_info.has_trns)
            self.assertEqual(opt_info.trns_len, 1)
        decoded = mod.decode_png_for_loader(opt, strict_chunks=True)
        self.assertEqual(decoded.channels, 4)
        self.assertEqual(decoded.pixels, bytes(px))

    def test_grayscale_l_and_subbyte_packing_preserves_1_channel(self) -> None:
        # 1) 二值掩膜（对齐 food_zero_mask.png）：应可无损压为 1-bit color_type=0，保持 1 通道
        w, h = 24, 20
        bin_px = bytes(255 if (x + y) % 3 == 0 else 0 for y in range(h) for x in range(w))
        orig_bin = _make_raw_png(w, h, 8, 0, _with_filter_zero(bin_px, h, w), compress_level=1)
        opt_bin, _, _, info_bin = mod.optimize_png_bytes(orig_bin)
        self.assertLess(len(opt_bin), len(orig_bin))
        self.assertEqual(info_bin.color_type, 0)
        self.assertEqual(info_bin.output_channels, 1)
        self.assertEqual(info_bin.bit_depth, 1)
        self.assertEqual(mod.decode_png_for_loader(opt_bin, strict_chunks=True).pixels, bin_px)

        # 2) 多灰阶 L：保持 color_type=0 8-bit，绝不转为 PLTE
        gray_px = bytes((x * 11 + y * 5) % 256 for y in range(h) for x in range(w))
        orig_gray = _make_raw_png(w, h, 8, 0, _with_filter_zero(gray_px, h, w), compress_level=1)
        opt_gray, _, _, info_gray = mod.optimize_png_bytes(orig_gray)
        self.assertLessEqual(len(opt_gray), len(orig_gray))
        self.assertEqual(info_gray.color_type, 0)
        self.assertEqual(info_gray.output_channels, 1)
        self.assertEqual(mod.decode_png_for_loader(opt_gray, strict_chunks=True).pixels, gray_px)

    def test_gray_alpha_la_preserves_color_type_4(self) -> None:
        w, h = 16, 16
        la = bytearray()
        for y in range(h):
            for x in range(w):
                la.extend(((x * 16) % 256, (y * 16) % 256))
        orig = _make_raw_png(w, h, 8, 4, _with_filter_zero(bytes(la), h, w * 2), compress_level=1)
        opt, _, _, info = mod.optimize_png_bytes(orig)
        self.assertLessEqual(len(opt), len(orig))
        self.assertEqual(info.color_type, 4)
        self.assertEqual(info.output_channels, 4)
        decoded = mod.decode_png_for_loader(opt, strict_chunks=True)
        self.assertEqual(decoded.raw_la, bytes(la))

    def test_unquantizable_large_rgb_stays_truecolor(self) -> None:
        w, h = 128, 96
        px = bytearray()
        for y in range(h):
            for x in range(w):
                r = (x * 2) & 0xFF
                g = (y * 2 + (x // 3)) & 0xFF
                b = ((x * 5 + y * 7) // 2) & 0xFF
                px.extend((r, g, b))
        orig = _make_raw_png(w, h, 8, 2, _with_filter_zero(bytes(px), h, w * 3), compress_level=1)

        opt, _, _, info = mod.optimize_png_bytes(orig)
        self.assertLess(len(opt), len(orig))
        self.assertEqual(info.color_type, 2)
        self.assertEqual(info.output_channels, 3)
        self.assertEqual(mod.decode_png_for_loader(opt, strict_chunks=True).pixels, bytes(px))

    def test_already_optimal_small_image_fallback_no_rewrite(self) -> None:
        w, h = 4, 4
        px = bytes([(i * 53) % 256 for i in range(w * h * 3)])
        seed = _make_raw_png(w, h, 8, 2, _with_filter_zero(px, h, w * 3), compress_level=9)
        optimal, _, _, _ = mod.optimize_png_bytes(seed)

        with tempfile.TemporaryDirectory() as tmp:
            p = Path(tmp) / "tiny.png"
            p.write_bytes(optimal)
            res = mod.optimize_file(p, dry_run=False, check_only=False)
            self.assertIsNone(res.error)
            self.assertFalse(res.changed)
            self.assertFalse(res.would_change)
            self.assertEqual(res.original_size, len(optimal))
            self.assertEqual(res.optimized_size, len(optimal))
            self.assertEqual(p.read_bytes(), optimal)

    def test_png_loader_constraints_validation(self) -> None:
        px = bytes([10, 20, 30] * 4)
        raw = _with_filter_zero(px, 2, 6)

        # 1) Adam7 隔行扫描必须被拦截
        adam7 = _make_raw_png(2, 2, 8, 2, raw, interlace=1)
        with self.assertRaises(mod.PngCompatibilityError):
            mod.inspect_png(adam7)
        with self.assertRaises(mod.PngCompatibilityError):
            mod.optimize_png_bytes(adam7)

        # 2) 16-bit PNG 必须被拦截
        png16 = _make_raw_png(2, 2, 16, 2, _with_filter_zero(bytes(24), 2, 12))
        with self.assertRaises(mod.PngCompatibilityError):
            mod.inspect_png(png16)

        # 3) RGB 4-bit 非法位深组合
        rgb4 = _make_raw_png(2, 2, 4, 2, _with_filter_zero(bytes(6), 2, 3))
        with self.assertRaises(mod.PngCompatibilityError):
            mod.inspect_png(rgb4)

        # 4) color_type=3 缺少 PLTE
        no_plte = _make_raw_png(2, 2, 8, 3, _with_filter_zero(bytes(4), 2, 2))
        with self.assertRaises(mod.PngCompatibilityError):
            mod.inspect_png(no_plte)

        # 5) color_type=2 附带 tRNS（png_loader.cpp 会忽略，存在透明语义分歧）
        rgb_trns = _make_raw_png(2, 2, 8, 2, raw, trns=b"\x00\x00\x00\x00\x00\x00")
        with self.assertRaises(mod.PngCompatibilityError):
            mod.inspect_png(rgb_trns)

        # 6) 损坏 CRC-32
        good = _make_raw_png(2, 2, 8, 2, raw)
        corrupt = bytearray(good)
        corrupt[-1] ^= 0x01
        with self.assertRaises(mod.PngCompatibilityError):
            mod.inspect_png(bytes(corrupt))

        # 7) 辅助 chunk 在 strict_chunks=True 时拦截，optimize_png_bytes 剥离后通过
        with_text = _make_raw_png(2, 2, 8, 2, raw, extra_chunks=[(b"tEXt", b"k\x00v")])
        info_loose = mod.inspect_png(with_text, strict_chunks=False)
        self.assertEqual(info_loose.ancillary_chunks, (b"tEXt",))
        with self.assertRaises(mod.PngCompatibilityError):
            mod.inspect_png(with_text, strict_chunks=True)
        cleaned, _, _, info_clean = mod.optimize_png_bytes(with_text)
        self.assertEqual(info_clean.ancillary_chunks, ())
        self.assertLess(len(cleaned), len(with_text))

    def test_numpy_and_pure_python_filter_parity(self) -> None:
        if not mod.HAS_NUMPY:
            self.skipTest("numpy 未安装，跳过双路径一致性校验")
        w, h = 19, 13
        scanlines = bytes((i * 37 + 11) % 256 for i in range(w * h * 3))
        np_cands = mod._filter_rows_numpy(scanlines, h, w * 3, 3)
        py_cands = mod._filter_rows_pure(scanlines, h, w * 3, 3)
        self.assertEqual(np_cands, py_cands)

    def test_cli_dry_run_check_apply_and_default_scope(self) -> None:
        # 校验默认扫描范围：精确覆盖 720P + 1080P 全量模板（与 manifest.json 模板数 x2 一致），严禁包含 icon.png
        import json

        manifest = json.loads((mod.REPO_ROOT / "resource" / "manifest.json").read_text(encoding="utf-8"))
        expected_total = int(manifest["templates"]["count"]) * 2
        defaults = mod.collect_png_paths(None)
        self.assertEqual(len(defaults), expected_total)
        self.assertEqual(len(defaults), 86)
        self.assertFalse(any(p.name == "icon.png" for p in defaults))

        w, h = 24, 16
        px = bytes([(x * 9 + y * 5) % 256 for y in range(h) for x in range(w) for _ in range(3)])
        # 让 R/G/B 不同以测试普通 RGB
        px_rgb = bytearray(px)
        for i in range(0, len(px_rgb), 3):
            px_rgb[i + 1] = (px_rgb[i + 1] + 40) & 0xFF
            px_rgb[i + 2] = (px_rgb[i + 2] + 90) & 0xFF
        raw = _with_filter_zero(bytes(px_rgb), h, w * 3)
        subopt = _make_raw_png(w, h, 8, 2, raw, extra_chunks=[(b"tEXt", b"a\x00b")], compress_level=1)

        with tempfile.TemporaryDirectory() as tmp:
            tpath = Path(tmp) / "sample.png"
            tpath.write_bytes(subopt)

            buf_out, buf_err = io.StringIO(), io.StringIO()
            with contextlib.redirect_stdout(buf_out), contextlib.redirect_stderr(buf_err):
                # --dry-run 不落盘
                rc_dry = mod.main(["--dry-run", "--paths", str(tpath)])
                self.assertEqual(rc_dry, 0)
                self.assertEqual(tpath.read_bytes(), subopt)

                # --check 检测到可优化项返回非零且不落盘
                rc_chk_before = mod.main(["--check", "--paths", str(tpath)])
                self.assertEqual(rc_chk_before, 1)
                self.assertEqual(tpath.read_bytes(), subopt)

                # 实际优化
                rc_apply = mod.main(["--paths", str(tpath)])
                self.assertEqual(rc_apply, 0)
                self.assertLess(tpath.stat().st_size, len(subopt))

                # 优化后 --check 通过
                rc_chk_after = mod.main(["--check", "--paths", str(tpath)])
                self.assertEqual(rc_chk_after, 0)

                # 放入不兼容 Adam7 PNG 后 --check 必失败
                bad_path = Path(tmp) / "adam7.png"
                bad_path.write_bytes(_make_raw_png(w, h, 8, 2, raw, interlace=1))
                rc_chk_bad = mod.main(["--check", "--paths", str(tmp)])
                self.assertEqual(rc_chk_bad, 1)


if __name__ == "__main__":
    unittest.main()
