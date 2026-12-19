#include "petit/perception/onnx/ops.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>

#include "petit/common/math/geometry.hpp"
#include "petit/common/vision/resize_area.hpp"

#if defined(__ARM_NEON) || defined(__aarch64__)
#include <arm_neon.h>
#define PETIT_ONNX_HAS_NEON 1
#else
#define PETIT_ONNX_HAS_NEON 0
#endif

namespace petit::perception::onnx {
namespace {

constexpr std::array<float, 256> make_u8_to_float_lut() noexcept {
    std::array<float, 256> t{};
    for (int i = 0; i < 256; ++i) {
        t[static_cast<std::size_t>(i)] = static_cast<float>(i) * kInv255;
    }
    return t;
}

constexpr std::array<float, 256> kU8ToFloatLut = make_u8_to_float_lut();

void fill_letterbox_borders(float* dst_r,
                            float* dst_g,
                            float* dst_b,
                            int input_w,
                            int input_h,
                            int pad_x,
                            int pad_y,
                            int nw,
                            int nh,
                            float pad_val) noexcept {
    const auto fill_span = [pad_val](float* ptr, std::size_t count) noexcept {
        std::fill_n(ptr, count, pad_val);
    };
    if (pad_y > 0) {
        const std::size_t top_elems = static_cast<std::size_t>(pad_y) * static_cast<std::size_t>(input_w);
        fill_span(dst_r, top_elems);
        fill_span(dst_g, top_elems);
        fill_span(dst_b, top_elems);
    }
    const int bot_y = pad_y + nh;
    if (bot_y < input_h) {
        const std::size_t off = static_cast<std::size_t>(bot_y) * static_cast<std::size_t>(input_w);
        const std::size_t bot_elems = static_cast<std::size_t>(input_h - bot_y) * static_cast<std::size_t>(input_w);
        fill_span(dst_r + off, bot_elems);
        fill_span(dst_g + off, bot_elems);
        fill_span(dst_b + off, bot_elems);
    }
    const int right_x = pad_x + nw;
    const int right_w = input_w - right_x;
    if (pad_x > 0 || right_w > 0) {
        for (int y = 0; y < nh; ++y) {
            const std::size_t row_off = static_cast<std::size_t>(pad_y + y) * static_cast<std::size_t>(input_w);
            if (pad_x > 0) {
                fill_span(dst_r + row_off, static_cast<std::size_t>(pad_x));
                fill_span(dst_g + row_off, static_cast<std::size_t>(pad_x));
                fill_span(dst_b + row_off, static_cast<std::size_t>(pad_x));
            }
            if (right_w > 0) {
                const std::size_t roff = row_off + static_cast<std::size_t>(right_x);
                fill_span(dst_r + roff, static_cast<std::size_t>(right_w));
                fill_span(dst_g + roff, static_cast<std::size_t>(right_w));
                fill_span(dst_b + roff, static_cast<std::size_t>(right_w));
            }
        }
    }
}

} // namespace

bool pack_bgr_to_nchw_rgb_into(const ImageView& img,
                               std::vector<float>& out_buf,
                               const FishDetLutTable* lut) {
    if (img.empty() || img.channels() < 3) {
        out_buf.clear();
        return false;
    }
    const int w = img.width();
    const int h = img.height();
    const int c = img.channels();
    const std::size_t plane = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    out_buf.resize(3u * plane);
    float* dst_r = out_buf.data();
    float* dst_g = dst_r + plane;
    float* dst_b = dst_g + plane;

    if (lut != nullptr) {
        const auto& lr = lut->lut[0];
        const auto& lg = lut->lut[1];
        const auto& lb = lut->lut[2];
        for (int y = 0; y < h; ++y) {
            const std::uint8_t* row = img.row(y);
            const std::size_t row_off = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
            float* rr = dst_r + row_off;
            float* gg = dst_g + row_off;
            float* bb = dst_b + row_off;
            for (int x = 0; x < w; ++x) {
                const std::uint8_t* p = row + static_cast<std::size_t>(x) * static_cast<std::size_t>(c);
                rr[x] = lr[p[2]];
                gg[x] = lg[p[1]];
                bb[x] = lb[p[0]];
            }
        }
        return true;
    }

#if PETIT_ONNX_HAS_NEON
    if (c == 3) {
        const float32x4_t vscale = vdupq_n_f32(kInv255);
        for (int y = 0; y < h; ++y) {
            const std::uint8_t* row = img.row(y);
            const std::size_t row_off = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
            float* rr = dst_r + row_off;
            float* gg = dst_g + row_off;
            float* bb = dst_b + row_off;
            int x = 0;
            for (; x + 16 <= w; x += 16) {
                const uint8x16x3_t bgr = vld3q_u8(row + static_cast<std::size_t>(x) * 3u);
                auto store16 = [&](uint8x16_t ch, float* dst) {
                    const uint16x8_t lo16 = vmovl_u8(vget_low_u8(ch));
                    const uint16x8_t hi16 = vmovl_u8(vget_high_u8(ch));
                    vst1q_f32(dst + 0, vmulq_f32(vcvtq_f32_u32(vmovl_u16(vget_low_u16(lo16))), vscale));
                    vst1q_f32(dst + 4, vmulq_f32(vcvtq_f32_u32(vmovl_u16(vget_high_u16(lo16))), vscale));
                    vst1q_f32(dst + 8, vmulq_f32(vcvtq_f32_u32(vmovl_u16(vget_low_u16(hi16))), vscale));
                    vst1q_f32(dst + 12, vmulq_f32(vcvtq_f32_u32(vmovl_u16(vget_high_u16(hi16))), vscale));
                };
                store16(bgr.val[2], rr + x);
                store16(bgr.val[1], gg + x);
                store16(bgr.val[0], bb + x);
            }
            for (; x < w; ++x) {
                const std::uint8_t* p = row + static_cast<std::size_t>(x) * 3u;
                rr[x] = kU8ToFloatLut[p[2]];
                gg[x] = kU8ToFloatLut[p[1]];
                bb[x] = kU8ToFloatLut[p[0]];
            }
        }
        return true;
    }
#endif

    for (int y = 0; y < h; ++y) {
        const std::uint8_t* row = img.row(y);
        const std::size_t row_off = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        float* rr = dst_r + row_off;
        float* gg = dst_g + row_off;
        float* bb = dst_b + row_off;
        if (c == 3) {
            for (int x = 0; x < w; ++x) {
                const std::uint8_t* p = row + static_cast<std::size_t>(x) * 3u;
                rr[x] = kU8ToFloatLut[p[2]];
                gg[x] = kU8ToFloatLut[p[1]];
                bb[x] = kU8ToFloatLut[p[0]];
            }
        } else {
            for (int x = 0; x < w; ++x) {
                const std::uint8_t* p = row + static_cast<std::size_t>(x) * static_cast<std::size_t>(c);
                rr[x] = kU8ToFloatLut[p[2]];
                gg[x] = kU8ToFloatLut[p[1]];
                bb[x] = kU8ToFloatLut[p[0]];
            }
        }
    }
    return true;
}

bool resize_area_and_pack_nchw_into(const ImageView& bgr_frame,
                                    int dst_w,
                                    int dst_h,
                                    Image& scratch_bgr,
                                    std::vector<float>& out_buf) {
    if (bgr_frame.empty() || bgr_frame.channels() < 3 || dst_w <= 0 || dst_h <= 0) {
        out_buf.clear();
        return false;
    }
    if (bgr_frame.width() == dst_w && bgr_frame.height() == dst_h) {
        return pack_bgr_to_nchw_rgb_into(bgr_frame, out_buf);
    }
    if (dst_w >= bgr_frame.width() && dst_h >= bgr_frame.height()) {
        const Image upscaled = resize(bgr_frame, dst_w, dst_h, InterpMode::Bilinear);
        return !upscaled.empty() && pack_bgr_to_nchw_rgb_into(upscaled.view(), out_buf);
    }
    const int c = bgr_frame.channels();
    if (scratch_bgr.width() != dst_w || scratch_bgr.height() != dst_h || scratch_bgr.channels() != c) {
        scratch_bgr = Image(dst_w, dst_h, c);
    }
    if (!common::resize_area_u8(bgr_frame.data(), bgr_frame.width(), bgr_frame.height(), bgr_frame.stride(), c,
                                scratch_bgr.data(), dst_w, dst_h, scratch_bgr.stride())) {
        out_buf.clear();
        return false;
    }
    return pack_bgr_to_nchw_rgb_into(scratch_bgr.view(), out_buf);
}

bool letterbox_bgr_to_nchw_into(const ImageView& bgr_frame,
                                int input_w,
                                int input_h,
                                std::vector<float>& out_buf,
                                LetterboxGeometry* out_geom,
                                const Rect* optional_roi,
                                double max_scale,
                                const FishDetLutTable* lut,
                                const LetterboxMaskBlendOptions* mask_opts,
                                int offset_x,
                                int offset_y,
                                int clip_w,
                                int clip_h,
                                bool use_area_when_downscale,
                                Image* out_letterbox_bgr) {
    LetterboxGeometry geom{};
    geom.input_w = input_w;
    geom.input_h = input_h;
    if (bgr_frame.empty() || bgr_frame.channels() < 3 || input_w <= 0 || input_h <= 0) {
        if (out_geom != nullptr) *out_geom = geom;
        out_buf.clear();
        return false;
    }

    const int full_w = bgr_frame.width();
    const int full_h = bgr_frame.height();
    Rect roi{0, 0, full_w, full_h};
    if (optional_roi != nullptr) {
        roi = optional_roi->clamped(full_w, full_h);
        if (roi.empty()) {
            if (out_geom != nullptr) *out_geom = geom;
            out_buf.clear();
            return false;
        }
    }

    const ImageView src = (optional_roi != nullptr) ? bgr_frame.subview(roi) : bgr_frame;
    const int sw = src.width();
    const int sh = src.height();
    const int sc = src.channels();

    double scale = std::min(static_cast<double>(input_w) / static_cast<double>(sw),
                            static_cast<double>(input_h) / static_cast<double>(sh));
    if (max_scale > 0.0 && scale > max_scale) {
        scale = max_scale;
    }
    const int nw = std::clamp(static_cast<int>(std::lround(static_cast<double>(sw) * scale)), 1, input_w);
    const int nh = std::clamp(static_cast<int>(std::lround(static_cast<double>(sh) * scale)), 1, input_h);
    const int pad_x = (input_w - nw) / 2;
    const int pad_y = (input_h - nh) / 2;

    geom.src_w = full_w;
    geom.src_h = full_h;
    geom.resized_w = nw;
    geom.resized_h = nh;
    geom.pad_x = pad_x;
    geom.pad_y = pad_y;
    geom.scale = scale;
    geom.roi_x = (optional_roi != nullptr) ? roi.x : offset_x;
    geom.roi_y = (optional_roi != nullptr) ? roi.y : offset_y;
    geom.roi_w = (optional_roi != nullptr) ? roi.w : sw;
    geom.roi_h = (optional_roi != nullptr) ? roi.h : sh;
    geom.clip_w = (clip_w > 0) ? clip_w : ((optional_roi != nullptr) ? full_w : (offset_x + sw));
    geom.clip_h = (clip_h > 0) ? clip_h : ((optional_roi != nullptr) ? full_h : (offset_y + sh));
    if (out_geom != nullptr) {
        *out_geom = geom;
    }

    const std::size_t plane = static_cast<std::size_t>(input_w) * static_cast<std::size_t>(input_h);
    out_buf.resize(3u * plane);
    float* dst_r = out_buf.data();
    float* dst_g = dst_r + plane;
    float* dst_b = dst_g + plane;

    fill_letterbox_borders(dst_r, dst_g, dst_b, input_w, input_h, pad_x, pad_y, nw, nh, kLetterboxPadFloat);

    if (out_letterbox_bgr != nullptr) {
        *out_letterbox_bgr = Image(input_w, input_h, 3, kLetterboxPadU8);
    }

    // 兼容 fish_fusion 缩小采用 Area 的路径。
    if (use_area_when_downscale && scale < 1.0 && mask_opts == nullptr) {
        Image resized(nw, nh, sc);
        if (!common::resize_area_u8(src.data(), sw, sh, src.stride(), sc, resized.data(), nw, nh, resized.stride())) {
            out_buf.clear();
            return false;
        }
        for (int y = 0; y < nh; ++y) {
            const std::uint8_t* srow = resized.row(y);
            const std::size_t dst_row =
                static_cast<std::size_t>(pad_y + y) * static_cast<std::size_t>(input_w) +
                static_cast<std::size_t>(pad_x);
            std::uint8_t* bgr_dst = (out_letterbox_bgr != nullptr)
                                        ? (out_letterbox_bgr->row(pad_y + y) + pad_x * 3)
                                        : nullptr;
            for (int x = 0; x < nw; ++x) {
                const std::uint8_t* sp = srow + static_cast<std::size_t>(x) * static_cast<std::size_t>(sc);
                const std::size_t idx = dst_row + static_cast<std::size_t>(x);
                if (bgr_dst != nullptr) {
                    bgr_dst[x * 3 + 0] = sp[0];
                    bgr_dst[x * 3 + 1] = sp[1];
                    bgr_dst[x * 3 + 2] = sp[2];
                }
                dst_r[idx] = (lut != nullptr) ? lut->lut[0][sp[2]] : kU8ToFloatLut[sp[2]];
                dst_g[idx] = (lut != nullptr) ? lut->lut[1][sp[1]] : kU8ToFloatLut[sp[1]];
                dst_b[idx] = (lut != nullptr) ? lut->lut[2][sp[0]] : kU8ToFloatLut[sp[0]];
            }
        }
        return true;
    }

    // 可选水体/木栈桥非水域灰化掩膜预处理。
    const bool has_water = (mask_opts != nullptr && !mask_opts->water_mask_small.empty() &&
                            mask_opts->water_mask_small.channels() == 1);
    const bool has_pier = (mask_opts != nullptr && !mask_opts->pier_mask_small.empty() &&
                           mask_opts->pier_mask_small.channels() == 1);
    const float blend = (mask_opts != nullptr) ? std::clamp(mask_opts->suppress_blend, 0.0f, 1.0f) : 0.0f;
    const bool apply_mask = (has_water || has_pier) && blend > 1e-4f;

    Image dilated_water;
    ImageView water_v = has_water ? mask_opts->water_mask_small : ImageView{};
    if (apply_mask && has_water && mask_opts->mask_dilate_small_px > 0) {
        const int k = 2 * std::clamp(mask_opts->mask_dilate_small_px, 0, 8) + 1;
        dilated_water = dilate_binary(water_v, make_ellipse_kernel(k, k).view());
        if (!dilated_water.empty()) {
            water_v = dilated_water.view();
        }
    }

    std::vector<int> wx_map;
    std::vector<int> px_map;
    const int mask_ref_w = (mask_opts != nullptr && mask_opts->full_src_w > 0) ? mask_opts->full_src_w : full_w;
    const int mask_ref_h = (mask_opts != nullptr && mask_opts->full_src_h > 0) ? mask_opts->full_src_h : full_h;
    if (apply_mask) {
        if (has_water) {
            const int mw = water_v.width();
            wx_map.resize(static_cast<std::size_t>(nw));
            for (int x = 0; x < nw; ++x) {
                const double sx_pos = static_cast<double>(roi.x) +
                                      (static_cast<double>(x) + 0.5) * static_cast<double>(roi.w) / nw;
                wx_map[static_cast<std::size_t>(x)] =
                    std::clamp(static_cast<int>(std::floor(sx_pos * static_cast<double>(mw) / mask_ref_w)), 0, mw - 1);
            }
        }
        if (has_pier) {
            const int pw = mask_opts->pier_mask_small.width();
            px_map.resize(static_cast<std::size_t>(nw));
            for (int x = 0; x < nw; ++x) {
                const double sx_pos = static_cast<double>(roi.x) +
                                      (static_cast<double>(x) + 0.5) * static_cast<double>(roi.w) / nw;
                px_map[static_cast<std::size_t>(x)] =
                    std::clamp(static_cast<int>(std::floor(sx_pos * static_cast<double>(pw) / mask_ref_w)), 0, pw - 1);
            }
        }
    }

    // 预计算 Q11 定点水平双线性坐标与权重表：零逐像素 std::floor/std::lround/double 与零中间缩放图。
    constexpr int kQBits = 11;
    constexpr int kQScale = 1 << kQBits; // 2048
    constexpr int kHalfRound = 1 << (2 * kQBits - 1);
    const double step_x = static_cast<double>(sw) / static_cast<double>(nw);
    const double step_y = static_cast<double>(sh) / static_cast<double>(nh);

    std::vector<int> x0_off(static_cast<std::size_t>(nw));
    std::vector<int> x1_off(static_cast<std::size_t>(nw));
    std::vector<int> wx_q11(static_cast<std::size_t>(nw));
    for (int x = 0; x < nw; ++x) {
        const double fx = (static_cast<double>(x) + 0.5) * step_x - 0.5;
        const int ix = static_cast<int>(std::floor(fx));
        const int wq = std::clamp(static_cast<int>(std::lround((fx - static_cast<double>(ix)) * kQScale)), 0, kQScale);
        x0_off[static_cast<std::size_t>(x)] = std::clamp(ix, 0, sw - 1) * sc;
        x1_off[static_cast<std::size_t>(x)] = std::clamp(ix + 1, 0, sw - 1) * sc;
        wx_q11[static_cast<std::size_t>(x)] = wq;
    }

    const float* lut_r = (lut != nullptr) ? lut->lut[0] : kU8ToFloatLut.data();
    const float* lut_g = (lut != nullptr) ? lut->lut[1] : kU8ToFloatLut.data();
    const float* lut_b = (lut != nullptr) ? lut->lut[2] : kU8ToFloatLut.data();
    const float keep = 1.0f - blend;
    const float pad_mix = kLetterboxPadFloat * blend;

    for (int y = 0; y < nh; ++y) {
        const double fy = (static_cast<double>(y) + 0.5) * step_y - 0.5;
        const int iy = static_cast<int>(std::floor(fy));
        const int wy1 = std::clamp(static_cast<int>(std::lround((fy - static_cast<double>(iy)) * kQScale)), 0, kQScale);
        const int wy0 = kQScale - wy1;
        const std::uint8_t* r0 = src.row(std::clamp(iy, 0, sh - 1));
        const std::uint8_t* r1 = src.row(std::clamp(iy + 1, 0, sh - 1));

        const std::size_t dst_row =
            static_cast<std::size_t>(pad_y + y) * static_cast<std::size_t>(input_w) +
            static_cast<std::size_t>(pad_x);
        float* dr = dst_r + dst_row;
        float* dg = dst_g + dst_row;
        float* db = dst_b + dst_row;
        std::uint8_t* bgr_dst = (out_letterbox_bgr != nullptr)
                                    ? (out_letterbox_bgr->row(pad_y + y) + pad_x * 3)
                                    : nullptr;

        if (!apply_mask && bgr_dst == nullptr) {
            // 主快路径：融合 Q11 定点双线性 + 查表归一化写入 NCHW。
            for (int x = 0; x < nw; ++x) {
                const int o0 = x0_off[static_cast<std::size_t>(x)];
                const int o1 = x1_off[static_cast<std::size_t>(x)];
                const int wx1 = wx_q11[static_cast<std::size_t>(x)];
                const int wx0 = kQScale - wx1;
                const std::uint8_t* p00 = r0 + o0;
                const std::uint8_t* p10 = r0 + o1;
                const std::uint8_t* p01 = r1 + o0;
                const std::uint8_t* p11 = r1 + o1;

                const int tb = p00[0] * wx0 + p10[0] * wx1;
                const int bb = p01[0] * wx0 + p11[0] * wx1;
                const int vb = (tb * wy0 + bb * wy1 + kHalfRound) >> (2 * kQBits);

                const int tg = p00[1] * wx0 + p10[1] * wx1;
                const int bg = p01[1] * wx0 + p11[1] * wx1;
                const int vg = (tg * wy0 + bg * wy1 + kHalfRound) >> (2 * kQBits);

                const int tr = p00[2] * wx0 + p10[2] * wx1;
                const int br = p01[2] * wx0 + p11[2] * wx1;
                const int vr = (tr * wy0 + br * wy1 + kHalfRound) >> (2 * kQBits);

                dr[x] = lut_r[vr];
                dg[x] = lut_g[vg];
                db[x] = lut_b[vb];
            }
        } else {
            const std::uint8_t* wrow = nullptr;
            const std::uint8_t* prow = nullptr;
            if (apply_mask) {
                const double sy_pos = static_cast<double>(roi.y) +
                                      (static_cast<double>(y) + 0.5) * static_cast<double>(roi.h) / nh;
                if (has_water) {
                    const int mh = water_v.height();
                    const int wy = std::clamp(
                        static_cast<int>(std::floor(sy_pos * static_cast<double>(mh) / mask_ref_h)), 0, mh - 1);
                    wrow = water_v.row(wy);
                }
                if (has_pier) {
                    const int ph = mask_opts->pier_mask_small.height();
                    const int py = std::clamp(
                        static_cast<int>(std::floor(sy_pos * static_cast<double>(ph) / mask_ref_h)), 0, ph - 1);
                    prow = mask_opts->pier_mask_small.row(py);
                }
            }
            for (int x = 0; x < nw; ++x) {
                const int o0 = x0_off[static_cast<std::size_t>(x)];
                const int o1 = x1_off[static_cast<std::size_t>(x)];
                const int wx1 = wx_q11[static_cast<std::size_t>(x)];
                const int wx0 = kQScale - wx1;
                const std::uint8_t* p00 = r0 + o0;
                const std::uint8_t* p10 = r0 + o1;
                const std::uint8_t* p01 = r1 + o0;
                const std::uint8_t* p11 = r1 + o1;

                const int vb = ((p00[0] * wx0 + p10[0] * wx1) * wy0 +
                                (p01[0] * wx0 + p11[0] * wx1) * wy1 + kHalfRound) >> (2 * kQBits);
                const int vg = ((p00[1] * wx0 + p10[1] * wx1) * wy0 +
                                (p01[1] * wx0 + p11[1] * wx1) * wy1 + kHalfRound) >> (2 * kQBits);
                const int vr = ((p00[2] * wx0 + p10[2] * wx1) * wy0 +
                                (p01[2] * wx0 + p11[2] * wx1) * wy1 + kHalfRound) >> (2 * kQBits);

                if (bgr_dst != nullptr) {
                    bgr_dst[x * 3 + 0] = static_cast<std::uint8_t>(vb);
                    bgr_dst[x * 3 + 1] = static_cast<std::uint8_t>(vg);
                    bgr_dst[x * 3 + 2] = static_cast<std::uint8_t>(vr);
                }

                float fr = lut_r[vr];
                float fg = lut_g[vg];
                float fb = lut_b[vb];
                if (apply_mask) {
                    const bool in_pier = (prow != nullptr && prow[px_map[static_cast<std::size_t>(x)]] != 0);
                    const bool in_water = (wrow == nullptr || wrow[wx_map[static_cast<std::size_t>(x)]] != 0);
                    if (in_pier || !in_water) {
                        fr = fr * keep + pad_mix;
                        fg = fg * keep + pad_mix;
                        fb = fb * keep + pad_mix;
                    }
                }
                dr[x] = fr;
                dg[x] = fg;
                db[x] = fb;
            }
        }
    }
    return true;
}

std::vector<YoloBox> nms_yolo_boxes(std::vector<YoloBox> candidates,
                                    double iou_threshold,
                                    bool class_aware) {
    if (candidates.empty()) {
        return {};
    }
    std::stable_sort(candidates.begin(), candidates.end(), [](const YoloBox& a, const YoloBox& b) {
        if (a.score != b.score) return a.score > b.score;
        if (a.class_id != b.class_id) return a.class_id < b.class_id;
        if (a.x1 != b.x1) return a.x1 < b.x1;
        return a.y1 < b.y1;
    });

    std::vector<YoloBox> kept;
    kept.reserve(candidates.size());
    std::vector<std::uint8_t> suppressed(candidates.size(), 0);
    for (std::size_t i = 0; i < candidates.size(); ++i) {
        if (suppressed[i] != 0) {
            continue;
        }
        kept.push_back(candidates[i]);
        for (std::size_t j = i + 1; j < candidates.size(); ++j) {
            if (suppressed[j] != 0) {
                continue;
            }
            if (class_aware && candidates[i].class_id != candidates[j].class_id) {
                continue;
            }
            if (common::box_iou(candidates[i], candidates[j]) > iou_threshold) {
                suppressed[j] = 1;
            }
        }
    }
    return kept;
}

std::vector<YoloBox> decode_yolo_ultralytics(const float* raw_output,
                                             std::span<const int64_t> out_shape,
                                             const LetterboxGeometry& geom,
                                             float default_conf,
                                             double nms_iou,
                                             int expected_classes,
                                             std::span<const float> per_class_conf,
                                             bool class_aware_nms) {
    if (raw_output == nullptr || !std::isfinite(geom.scale) || geom.scale <= 1e-9 ||
        geom.src_w <= 0 || geom.src_h <= 0) {
        return {};
    }
    int64_t d0 = 0;
    int64_t d1 = 0;
    if (out_shape.size() == 3u && out_shape[0] == 1) {
        d0 = out_shape[1];
        d1 = out_shape[2];
    } else if (out_shape.size() == 2u) {
        d0 = out_shape[0];
        d1 = out_shape[1];
    } else {
        return {};
    }
    if (d0 <= 0 || d1 <= 0) {
        return {};
    }

    bool channels_first = true;
    if (d0 < 5 && d1 >= 5) {
        channels_first = false;
    } else if (d1 < 5 && d0 >= 5) {
        channels_first = true;
    } else if (expected_classes > 0) {
        const int64_t exp_attrs = 4 + expected_classes;
        if (d0 == exp_attrs && d1 != exp_attrs) {
            channels_first = true;
        } else if (d1 == exp_attrs && d0 != exp_attrs) {
            channels_first = false;
        } else {
            channels_first = (d0 <= d1);
        }
    } else {
        channels_first = (d0 <= d1);
    }

    const std::size_t num_attrs = static_cast<std::size_t>(channels_first ? d0 : d1);
    const std::size_t num_anchors = static_cast<std::size_t>(channels_first ? d1 : d0);
    if (num_attrs < 5u || num_anchors == 0u) {
        return {};
    }
    std::size_t num_classes = num_attrs - 4u;
    if (expected_classes > 0 && num_classes > static_cast<std::size_t>(expected_classes)) {
        num_classes = static_cast<std::size_t>(expected_classes);
    }

    float min_conf = default_conf;
    for (float c : per_class_conf) {
        if (c < min_conf) {
            min_conf = c;
        }
    }

    const double inv_scale = 1.0 / geom.scale;
    const double ox_base = static_cast<double>(geom.roi_x);
    const double oy_base = static_cast<double>(geom.roi_y);
    const double clip_x0 = std::max(0.0, ox_base);
    const double clip_y0 = std::max(0.0, oy_base);
    const double max_w = static_cast<double>(geom.clip_w > 0 ? geom.clip_w : geom.src_w);
    const double max_h = static_cast<double>(geom.clip_h > 0 ? geom.clip_h : geom.src_h);
    const double clip_x1 = (geom.roi_w > 0)
                               ? std::clamp(ox_base + static_cast<double>(geom.roi_w), clip_x0, max_w)
                               : max_w;
    const double clip_y1 = (geom.roi_h > 0)
                               ? std::clamp(oy_base + static_cast<double>(geom.roi_h), clip_y0, max_h)
                               : max_h;

    std::vector<YoloBox> candidates;
    auto push_if_valid = [&](float cx_f, float cy_f, float bw_f, float bh_f, float score, int cls) {
        const float thr = (static_cast<std::size_t>(cls) < per_class_conf.size())
                              ? per_class_conf[static_cast<std::size_t>(cls)]
                              : default_conf;
        if (score < thr) {
            return;
        }
        if (!std::isfinite(cx_f) || !std::isfinite(cy_f) || !std::isfinite(bw_f) || !std::isfinite(bh_f) ||
            bw_f <= 0.0f || bh_f <= 0.0f) {
            return;
        }
        const double ox = ox_base + (static_cast<double>(cx_f) - static_cast<double>(geom.pad_x)) * inv_scale;
        const double oy = oy_base + (static_cast<double>(cy_f) - static_cast<double>(geom.pad_y)) * inv_scale;
        const double ow = static_cast<double>(bw_f) * inv_scale;
        const double oh = static_cast<double>(bh_f) * inv_scale;
        const double x1 = std::clamp(ox - ow * 0.5, clip_x0, clip_x1);
        const double y1 = std::clamp(oy - oh * 0.5, clip_y0, clip_y1);
        const double x2 = std::clamp(ox + ow * 0.5, clip_x0, clip_x1);
        const double y2 = std::clamp(oy + oh * 0.5, clip_y0, clip_y1);
        if (x2 <= x1 || y2 <= y1) {
            return;
        }
        candidates.push_back(YoloBox{x1, y1, x2, y2, score, cls});
    };

    if (channels_first) {
        const float* p_cx = raw_output;
        const float* p_cy = raw_output + num_anchors;
        const float* p_bw = raw_output + 2u * num_anchors;
        const float* p_bh = raw_output + 3u * num_anchors;
        const float* p_cls_base = raw_output + 4u * num_anchors;

        if (num_classes == 2u) {
            const float* c0 = p_cls_base;
            const float* c1 = p_cls_base + num_anchors;
            for (std::size_t i = 0; i < num_anchors; ++i) {
                const float s0 = c0[i];
                const float s1 = c1[i];
                int best_cls = -1;
                float best_sc = -1.0f;
                if (std::isfinite(s0) && s0 > best_sc) {
                    best_sc = s0;
                    best_cls = 0;
                }
                if (std::isfinite(s1) && s1 > best_sc) {
                    best_sc = s1;
                    best_cls = 1;
                }
                if (best_cls >= 0 && best_sc >= min_conf) {
                    push_if_valid(p_cx[i], p_cy[i], p_bw[i], p_bh[i], best_sc, best_cls);
                }
            }
        } else {
            for (std::size_t i = 0; i < num_anchors; ++i) {
                int best_cls = -1;
                float best_sc = -1.0f;
                for (std::size_t c = 0; c < num_classes; ++c) {
                    const float s = p_cls_base[c * num_anchors + i];
                    if (std::isfinite(s) && s > best_sc) {
                        best_sc = s;
                        best_cls = static_cast<int>(c);
                    }
                }
                if (best_cls >= 0 && best_sc >= min_conf) {
                    push_if_valid(p_cx[i], p_cy[i], p_bw[i], p_bh[i], best_sc, best_cls);
                }
            }
        }
    } else {
        for (std::size_t i = 0; i < num_anchors; ++i) {
            const float* row = raw_output + i * num_attrs;
            int best_cls = -1;
            float best_sc = -1.0f;
            for (std::size_t c = 0; c < num_classes; ++c) {
                const float s = row[4u + c];
                if (std::isfinite(s) && s > best_sc) {
                    best_sc = s;
                    best_cls = static_cast<int>(c);
                }
            }
            if (best_cls >= 0 && best_sc >= min_conf) {
                push_if_valid(row[0], row[1], row[2], row[3], best_sc, best_cls);
            }
        }
    }

    return nms_yolo_boxes(std::move(candidates), nms_iou, class_aware_nms);
}

} // namespace petit::perception::onnx
