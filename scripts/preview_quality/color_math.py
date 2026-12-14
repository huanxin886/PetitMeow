#!/usr/bin/env python3
"""Color-space conversion, linear sRGB blending, CIEDE2000, and range/YUV models.

References:
- W3C CSS Color Module Level 4 (sRGB transfer function):
  https://www.w3.org/TR/css-color-4/#color-conversion-code
- IEC 61966-2-1 / Lindbloom sRGB D65 to CIE XYZ (1931 2-deg) matrix.
- G. Sharma, W. Wu, and E. N. Dalal, "The CIEDE2000 Color-Difference Formula:
  Implementation Notes, Supplementary Test Data, and Mathematical Observations,"
  Color Research and Application, vol. 30, no. 1, pp. 21-30, Feb. 2005.
- ITU-R BT.601 / BT.709 YCbCr matrices for limited- vs full-range mismatch detection.
"""

from __future__ import annotations

import math
from dataclasses import dataclass
from typing import Sequence, Tuple

# Reference white for native SDR sRGB (D65 2-degree observer, Yn = 1.0).
# Row sums of the IEC 61966-2-1 sRGB->XYZ matrix match these exact white values.
D65_WHITE_XYZ: Tuple[float, float, float] = (0.95047, 1.00000, 1.08883)
COLOR_SPACE_METADATA = {
    "color_space": "sRGB",
    "transfer_function": "IEC 61966-2-1 / W3C CSS Color 4 sRGB",
    "range": "full_0_255",
    "reference_white": "D65 (0.95047, 1.00000, 1.08883)",
    "chromatic_adaptation": "none (native sRGB D65 to Lab D65)",
}

# Exact CIE 1976 Lab rational constants.
_LAB_EPSILON = 216.0 / 24389.0
_LAB_KAPPA = 24389.0 / 27.0

# Document section 3.1 offline 50/50 linear sRGB blend unit-test vectors:
# (code_a, code_b, naive_avg, expected_unrounded_8bit, expected_rounded_8bit).
SRGB_LINEAR_BLEND_VECTORS: Tuple[Tuple[int, int, float, float, int], ...] = (
    (0, 255, 127.5, 187.516, 188),
    (16, 235, 125.5, 173.017, 173),
    (32, 96, 64.0, 72.498, 72),
    (64, 192, 128.0, 146.406, 146),
    (128, 128, 128.0, 128.000, 128),
    (0, 64, 32.0, 44.428, 44),
)

# Representative pairs from Sharma, Wu, Dalal (2005) Table 1 covering:
# standard chromatic differences, hue wrap-around across 0/360 deg,
# blue rotation term R_T, near-neutral low chroma, and zero-chroma grey pairs.
# Format: (pair_id, (L1, a1, b1), (L2, a2, b2), expected_de00)
SHARMA_2005_CIEDE2000_VECTORS: Tuple[
    Tuple[int, Tuple[float, float, float], Tuple[float, float, float], float], ...
] = (
    (1, (50.0000, 2.6772, -79.7751), (50.0000, 0.0000, -82.7485), 2.0425),
    (2, (50.0000, 3.1571, -77.2803), (50.0000, 0.0000, -82.7485), 2.8615),
    (3, (50.0000, 2.8361, -74.0200), (50.0000, 0.0000, -82.7485), 3.4412),
    (4, (50.0000, -1.3802, -84.2814), (50.0000, 0.0000, -82.7485), 1.0000),
    (7, (50.0000, 0.0000, 0.0000), (50.0000, -1.0000, 2.0000), 2.3669),
    (8, (50.0000, -1.0000, 2.0000), (50.0000, 0.0000, 0.0000), 2.3669),
    (9, (50.0000, 2.4900, -0.0010), (50.0000, -2.4900, 0.0009), 7.1792),
    (17, (50.0000, 2.5000, 0.0000), (73.0000, 25.0000, -18.0000), 27.1492),
    (18, (50.0000, 2.5000, 0.0000), (61.0000, -5.0000, 29.0000), 22.8977),
    (19, (50.0000, 2.5000, 0.0000), (56.0000, -27.0000, -3.0000), 31.9030),
    (20, (50.0000, 2.5000, 0.0000), (58.0000, 24.0000, 15.0000), 19.4535),
    (21, (50.0000, 2.5000, 0.0000), (50.0000, 3.1736, 0.5854), 1.0000),
    (22, (50.0000, 2.5000, 0.0000), (50.0000, 3.2972, 0.0000), 1.0000),
    (23, (50.0000, 2.5000, 0.0000), (50.0000, 1.8634, 0.5757), 1.0000),
    (24, (50.0000, 2.5000, 0.0000), (50.0000, 3.2592, 0.3350), 1.0000),
    (25, (60.2574, -34.0099, 36.2677), (60.4626, -34.1751, 39.4387), 1.2644),
    (26, (63.0109, -31.0961, -5.8663), (62.8187, -29.7946, -4.0864), 1.2630),
    (27, (61.2901, 3.7196, -5.3901), (61.4292, 2.2480, -4.9620), 1.8731),
    (28, (35.0831, -44.1164, 3.7933), (35.0232, -40.0716, 1.5901), 1.8645),
    (29, (22.7233, 20.0904, -46.6940), (23.0331, 14.9730, -42.5619), 2.0373),
    (30, (36.4612, 47.8580, 18.3852), (36.2715, 50.5065, 21.2231), 1.4146),
    (31, (90.8027, -2.0831, 1.4410), (91.1528, -1.6435, 0.0447), 1.4441),
    (32, (90.9257, -0.5406, -0.9208), (88.6381, -0.8985, -0.7239), 1.5381),
    (33, (6.7747, -0.2908, -2.4247), (5.8714, -0.0985, -2.2286), 0.6377),
    (34, (2.0776, 0.0795, -1.1350), (0.9033, -0.0636, -0.5514), 0.9082),
)


def clamp_u8(value: float) -> int:
    """Round half-to-even and clamp to 8-bit unsigned integer [0, 255]."""
    rounded = int(round(value))
    if rounded < 0:
        return 0
    if rounded > 255:
        return 255
    return rounded


def srgb_to_linear(value: float) -> float:
    """Decode normalized sRGB [0, 1] channel to linear-light RGB (W3C CSS Color 4)."""
    sign = -1.0 if value < 0.0 else 1.0
    av = abs(value)
    if av <= 0.04045:
        return value / 12.92
    return sign * (((av + 0.055) / 1.055) ** 2.4)


def linear_to_srgb(value: float) -> float:
    """Encode linear-light RGB [0, 1] channel to normalized sRGB (W3C CSS Color 4)."""
    sign = -1.0 if value < 0.0 else 1.0
    av = abs(value)
    if av > 0.0031308:
        return sign * (1.055 * (av ** (1.0 / 2.4)) - 0.055)
    return 12.92 * value


# Precomputed LUT speeds up per-pixel sRGB->linear conversion across full images.
_SRGB_U8_TO_LINEAR_LUT: Tuple[float, ...] = tuple(
    srgb_to_linear(i / 255.0) for i in range(256)
)


def srgb_u8_to_linear(code: int) -> float:
    """Decode an 8-bit sRGB integer code [0, 255] into linear light [0, 1]."""
    if 0 <= code <= 255:
        return _SRGB_U8_TO_LINEAR_LUT[code]
    return srgb_to_linear(code / 255.0)


def linear_blend_srgb_channel(code_a: int, code_b: int, weight_b: float = 0.5) -> Tuple[float, int]:
    """Blend two 8-bit sRGB codes in linear light and encode back once.

    Returns (unrounded_8bit_code, rounded_8bit_code).
    """
    lin_a = srgb_u8_to_linear(code_a)
    lin_b = srgb_u8_to_linear(code_b)
    lin_mid = (1.0 - weight_b) * lin_a + weight_b * lin_b
    unrounded = linear_to_srgb(lin_mid) * 255.0
    return unrounded, clamp_u8(unrounded)


def linear_blend_srgb_rgb(
    rgb_a: Tuple[int, int, int],
    rgb_b: Tuple[int, int, int],
    weight_b: float = 0.5,
) -> Tuple[int, int, int]:
    """Blend two 8-bit sRGB RGB triplets in linear light."""
    return (
        linear_blend_srgb_channel(rgb_a[0], rgb_b[0], weight_b)[1],
        linear_blend_srgb_channel(rgb_a[1], rgb_b[1], weight_b)[1],
        linear_blend_srgb_channel(rgb_a[2], rgb_b[2], weight_b)[1],
    )


def srgb_u8_to_xyz_d65(r: int, g: int, b: int) -> Tuple[float, float, float]:
    """Convert 8-bit full-range sRGB to CIE XYZ (D65 reference white, Yn=1)."""
    rl = srgb_u8_to_linear(r)
    gl = srgb_u8_to_linear(g)
    bl = srgb_u8_to_linear(b)
    x = 0.4124564 * rl + 0.3575761 * gl + 0.1804375 * bl
    y = 0.2126729 * rl + 0.7151522 * gl + 0.0721750 * bl
    z = 0.0193339 * rl + 0.1191920 * gl + 0.9503041 * bl
    return (x, y, z)


def _lab_f(t: float) -> float:
    if t > _LAB_EPSILON:
        return t ** (1.0 / 3.0)
    return (_LAB_KAPPA * t + 16.0) / 116.0


def xyz_to_lab_d65(
    x: float,
    y: float,
    z: float,
    white: Tuple[float, float, float] = D65_WHITE_XYZ,
) -> Tuple[float, float, float]:
    """Convert CIE XYZ to CIE 1976 L*a*b* under the specified reference white."""
    fx = _lab_f(x / white[0])
    fy = _lab_f(y / white[1])
    fz = _lab_f(z / white[2])
    l_star = 116.0 * fy - 16.0
    a_star = 500.0 * (fx - fy)
    b_star = 200.0 * (fy - fz)
    return (l_star, a_star, b_star)


def srgb_u8_to_lab_d65(r: int, g: int, b: int) -> Tuple[float, float, float]:
    """Convert 8-bit full-range sRGB to CIE Lab (D65) via linear RGB -> XYZ."""
    x, y, z = srgb_u8_to_xyz_d65(r, g, b)
    return xyz_to_lab_d65(x, y, z, D65_WHITE_XYZ)


def ciede2000(
    lab1: Tuple[float, float, float],
    lab2: Tuple[float, float, float],
    k_l: float = 1.0,
    k_c: float = 1.0,
    k_h: float = 1.0,
) -> float:
    """Compute CIEDE2000 color difference (Sharma, Wu, Dalal 2005)."""
    l1, a1, b1 = lab1
    l2, a2, b2 = lab2

    c1 = math.hypot(a1, b1)
    c2 = math.hypot(a2, b2)
    c_bar = 0.5 * (c1 + c2)
    c_bar7 = c_bar ** 7
    pow25_7 = 25.0 ** 7
    g = 0.5 * (1.0 - math.sqrt(c_bar7 / (c_bar7 + pow25_7)))

    a1_p = (1.0 + g) * a1
    a2_p = (1.0 + g) * a2
    c1_p = math.hypot(a1_p, b1)
    c2_p = math.hypot(a2_p, b2)

    def _hue_deg(ap: float, bp: float) -> float:
        if ap == 0.0 and bp == 0.0:
            return 0.0
        deg = math.degrees(math.atan2(bp, ap))
        return deg + 360.0 if deg < 0.0 else deg

    h1_p = _hue_deg(a1_p, b1)
    h2_p = _hue_deg(a2_p, b2)

    dl_p = l2 - l1
    dc_p = c2_p - c1_p

    c_prod = c1_p * c2_p
    if c_prod == 0.0:
        dh_p = 0.0
    else:
        dh = h2_p - h1_p
        if abs(dh) <= 180.0:
            dh_p = dh
        elif dh > 180.0:
            dh_p = dh - 360.0
        else:
            dh_p = dh + 360.0

    d_big_h_p = 2.0 * math.sqrt(c_prod) * math.sin(math.radians(0.5 * dh_p))

    l_bar_p = 0.5 * (l1 + l2)
    c_bar_p = 0.5 * (c1_p + c2_p)
    if c_prod == 0.0:
        h_bar_p = h1_p + h2_p
    else:
        h_sum = h1_p + h2_p
        if abs(h1_p - h2_p) <= 180.0:
            h_bar_p = 0.5 * h_sum
        elif h_sum < 360.0:
            h_bar_p = 0.5 * (h_sum + 360.0)
        else:
            h_bar_p = 0.5 * (h_sum - 360.0)

    t = (
        1.0
        - 0.17 * math.cos(math.radians(h_bar_p - 30.0))
        + 0.24 * math.cos(math.radians(2.0 * h_bar_p))
        + 0.32 * math.cos(math.radians(3.0 * h_bar_p + 6.0))
        - 0.20 * math.cos(math.radians(4.0 * h_bar_p - 63.0))
    )

    d_theta = 30.0 * math.exp(-(((h_bar_p - 275.0) / 25.0) ** 2))
    c_bar_p7 = c_bar_p ** 7
    r_c = 2.0 * math.sqrt(c_bar_p7 / (c_bar_p7 + pow25_7))
    l_shift_sq = (l_bar_p - 50.0) ** 2
    s_l = 1.0 + (0.015 * l_shift_sq) / math.sqrt(20.0 + l_shift_sq)
    s_c = 1.0 + 0.045 * c_bar_p
    s_h = 1.0 + 0.015 * c_bar_p * t
    r_t = -math.sin(math.radians(2.0 * d_theta)) * r_c

    term_l = dl_p / (k_l * s_l)
    term_c = dc_p / (k_c * s_c)
    term_h = d_big_h_p / (k_h * s_h)
    val = term_l * term_l + term_c * term_c + term_h * term_h + r_t * term_c * term_h
    return math.sqrt(max(0.0, val))


def delta_e00_srgb_u8(
    rgb1: Tuple[int, int, int],
    rgb2: Tuple[int, int, int],
) -> float:
    """Compute CIEDE2000 between two 8-bit full-range sRGB pixels (never directly on RGB)."""
    if rgb1 == rgb2:
        return 0.0
    return ciede2000(srgb_u8_to_lab_d65(*rgb1), srgb_u8_to_lab_d65(*rgb2))


def rgb_to_rec709_luma(r: int, g: int, b: int) -> float:
    """Rec.709 / sRGB luma Y in [0, 255] used consistently for SSIM and sharpness."""
    return 0.2126 * r + 0.7152 * g + 0.0722 * b


def rgb_to_hsv_saturation(r: int, g: int, b: int) -> float:
    """Compute HSV saturation in [0, 1] for saturation-shift diagnostics."""
    mx = max(r, g, b)
    if mx == 0:
        return 0.0
    mn = min(r, g, b)
    return (mx - mn) / float(mx)


# --- Range & YUV/RGB matrix transforms for color mismatch synthesis/detection ---

def compress_full_to_limited_rgb(r: int, g: int, b: int) -> Tuple[int, int, int]:
    """Simulate full-range [0,255] RGB crushed into studio limited range [16,235]."""
    scale = 219.0 / 255.0
    return (
        clamp_u8(16.0 + r * scale),
        clamp_u8(16.0 + g * scale),
        clamp_u8(16.0 + b * scale),
    )


def expand_limited_to_full_rgb(r: int, g: int, b: int) -> Tuple[int, int, int]:
    """Simulate full-range RGB mistakenly expanded as limited [16,235] (clips shadows/highlights)."""
    scale = 255.0 / 219.0
    return (
        clamp_u8((r - 16.0) * scale),
        clamp_u8((g - 16.0) * scale),
        clamp_u8((b - 16.0) * scale),
    )


def _rgb_to_ycbcr(
    r: int, g: int, b: int, kr: float, kb: float, limited: bool
) -> Tuple[float, float, float]:
    kg = 1.0 - kr - kb
    rf = r / 255.0
    gf = g / 255.0
    bf = b / 255.0
    y = kr * rf + kg * gf + kb * bf
    cb = 0.5 * (bf - y) / (1.0 - kb)
    cr = 0.5 * (rf - y) / (1.0 - kr)
    if limited:
        return (16.0 + 219.0 * y, 128.0 + 224.0 * cb, 128.0 + 224.0 * cr)
    return (255.0 * y, 128.0 + 255.0 * cb, 128.0 + 255.0 * cr)


def _ycbcr_to_rgb(
    y_val: float, cb_val: float, cr_val: float, kr: float, kb: float, limited: bool
) -> Tuple[int, int, int]:
    kg = 1.0 - kr - kb
    if limited:
        y = (y_val - 16.0) / 219.0
        cb = (cb_val - 128.0) / 224.0
        cr = (cr_val - 128.0) / 224.0
    else:
        y = y_val / 255.0
        cb = (cb_val - 128.0) / 255.0
        cr = (cr_val - 128.0) / 255.0
    rf = y + 2.0 * (1.0 - kr) * cr
    bf = y + 2.0 * (1.0 - kb) * cb
    gf = (y - kr * rf - kb * bf) / kg
    return (clamp_u8(rf * 255.0), clamp_u8(gf * 255.0), clamp_u8(bf * 255.0))


def simulate_yuv_matrix_mismatch(
    r: int,
    g: int,
    b: int,
    encode_matrix: str = "bt709",
    decode_matrix: str = "bt601",
    encode_limited: bool = True,
    decode_limited: bool = True,
) -> Tuple[int, int, int]:
    """Encode RGB to YCbCr with one matrix/range and decode with another."""
    matrices = {
        "bt601": (0.299, 0.114),
        "bt709": (0.2126, 0.0722),
    }
    if encode_matrix not in matrices or decode_matrix not in matrices:
        raise ValueError(f"Unsupported YUV matrix: {encode_matrix} -> {decode_matrix}")
    enc_kr, enc_kb = matrices[encode_matrix]
    dec_kr, dec_kb = matrices[decode_matrix]
    y_val, cb_val, cr_val = _rgb_to_ycbcr(r, g, b, enc_kr, enc_kb, encode_limited)
    return _ycbcr_to_rgb(y_val, cb_val, cr_val, dec_kr, dec_kb, decode_limited)


@dataclass(frozen=True)
class ColorMathSelfCheckResult:
    passed: bool
    srgb_blend_max_abs_err: float
    ciede2000_max_abs_err: float
    failures: Tuple[str, ...]


def verify_color_math_reference_vectors(
    srgb_tol: float = 0.002,
    de00_tol: float = 0.0005,
) -> ColorMathSelfCheckResult:
    """Verify linear sRGB blend vectors (sec 3.1) and Sharma 2005 CIEDE2000 vectors."""
    failures = []
    max_srgb_err = 0.0
    for code_a, code_b, _naive, exp_unrounded, exp_u8 in SRGB_LINEAR_BLEND_VECTORS:
        got_unrounded, got_u8 = linear_blend_srgb_channel(code_a, code_b, 0.5)
        err = abs(got_unrounded - exp_unrounded)
        if err > max_srgb_err:
            max_srgb_err = err
        if err > srgb_tol or got_u8 != exp_u8:
            failures.append(
                f"sRGB blend ({code_a},{code_b}): got {got_unrounded:.3f}/{got_u8}, "
                f"expected {exp_unrounded:.3f}/{exp_u8}"
            )

    max_de00_err = 0.0
    for pair_id, lab1, lab2, exp_de in SHARMA_2005_CIEDE2000_VECTORS:
        got_de = ciede2000(lab1, lab2)
        err = abs(got_de - exp_de)
        if err > max_de00_err:
            max_de00_err = err
        if err > de00_tol:
            failures.append(
                f"Sharma2005 pair #{pair_id}: got {got_de:.4f}, expected {exp_de:.4f}"
            )

    return ColorMathSelfCheckResult(
        passed=not failures,
        srgb_blend_max_abs_err=round(max_srgb_err, 6),
        ciede2000_max_abs_err=round(max_de00_err, 6),
        failures=tuple(failures),
    )


def verify_srgb_blend_sequence(
    pairs: Sequence[Tuple[int, int, int]],
    max_code_error: int = 1,
) -> Tuple[bool, int, Tuple[str, ...]]:
    """Verify candidate 8-bit 50% linear blend outputs against reference (sec 4: <=1 code)."""
    max_err = 0
    failures = []
    for code_a, code_b, candidate_u8 in pairs:
        _, ref_u8 = linear_blend_srgb_channel(code_a, code_b, 0.5)
        err = abs(int(candidate_u8) - ref_u8)
        if err > max_err:
            max_err = err
        if err > max_code_error:
            failures.append(
                f"pair ({code_a},{code_b}): candidate={candidate_u8}, ref={ref_u8}, err={err}"
            )
    return (not failures, max_err, tuple(failures))
