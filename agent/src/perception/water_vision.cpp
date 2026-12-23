#include "petit/water_vision.hpp"
#include "water_internal.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

#include "petit/coastal_contour.hpp"
#include "petit/illuminant.hpp"

namespace petit {

using namespace water_detail;

const char* ocean_lighting_mode_to_string(OceanLightingMode mode) {
    switch (mode) {
    case OceanLightingMode::None: return "none";
    case OceanLightingMode::DeepOcean: return "deep_ocean";
    case OceanLightingMode::SunnyExt: return "sunny_ext";
    case OceanLightingMode::DarkHaze: return "dark_haze";
    case OceanLightingMode::WarmCyanEmerald: return "warm_cyan_emerald";
    case OceanLightingMode::DuskBlue: return "dusk_blue";
    case OceanLightingMode::PlumTwilight: return "plum_twilight";
    case OceanLightingMode::StrongSunsetGrayWorld: return "strong_sunset_gw";
    case OceanLightingMode::TropicalTeal: return "tropical_teal";
    case OceanLightingMode::CoffeeMirror: return "coffee_mirror";
    }
    return "none";
}

const char* coastal_seg_fallback_reason_to_string(CoastalSegFallbackReason reason) noexcept {
    switch (reason) {
    case CoastalSegFallbackReason::None: return "none";
    case CoastalSegFallbackReason::OnnxDisabled: return "onnx_disabled";
    case CoastalSegFallbackReason::ModelNotReady: return "model_not_ready";
    case CoastalSegFallbackReason::InferenceFailed: return "inference_failed";
    }
    return "model_not_ready";
}

const char* fish_quality_to_string(FishQuality q) {
    switch (q) {
    case FishQuality::Small: return "small";
    case FishQuality::Medium: return "medium";
    case FishQuality::Large: return "large";
    case FishQuality::Golden: return "golden";
    }
    return "medium";
}

Image build_hud_valid_mask_small(int w, int h, bool bazaar_layout, const CoordMapper* mapper) {
    Image m(w, h, 1, 255);
    int top_y = 0;
    int tl_x = 0;
    int tl_y = 0;
    int bl_x = 0;
    int bl_y = 0;
    int br_x = 0;
    int br_y = 0;
    int cast_x = 0;
    int cast_y = 0;

    if (mapper != nullptr) {
        // 按 safe_rect 真实边角与 MatchHeight 缩放系数映射到 (w, h)，消除 20:9 与挖孔 safe_insets 掩膜偏移。
        const double fw = static_cast<double>(std::max(1, mapper->frame_width()));
        const double fh = static_cast<double>(std::max(1, mapper->frame_height()));
        const double fx = static_cast<double>(w) / fw;
        const double fy = static_cast<double>(h) / fh;
        const Rect safe = mapper->safe_rect();
        const double s = std::max(0.25, mapper->scale());

        top_y = static_cast<int>(std::lround((safe.y + (bazaar_layout ? 92.0 : 90.0) * s) * fy));
        tl_x = static_cast<int>(std::lround((safe.x + (bazaar_layout ? 384.0 : 335.0) * s) * fx));
        tl_y = static_cast<int>(std::lround((safe.y + (bazaar_layout ? 270.0 : 245.0) * s) * fy));
        // 手机端左下固定摇杆 390*s × 315*s，右下动作按钮簇 320*s × 200*s，抛竿主按钮上沿圆弧 245*s × 275*s（均锚定 safe_rect 边角并覆盖外侧安全边距）。
        bl_x = static_cast<int>(std::lround((safe.x + 390.0 * s) * fx));
        bl_y = static_cast<int>(std::lround((safe.bottom() - 315.0 * s) * fy));
        br_x = static_cast<int>(std::lround((safe.right() - 320.0 * s) * fx));
        br_y = static_cast<int>(std::lround((safe.bottom() - 200.0 * s) * fy));
        cast_x = static_cast<int>(std::lround((safe.right() - 245.0 * s) * fx));
        cast_y = static_cast<int>(std::lround((safe.bottom() - 275.0 * s) * fy));
    } else {
        const double sx = static_cast<double>(w) / 1280.0;
        const double sy = static_cast<double>(h) / 720.0;
        top_y = static_cast<int>(std::lround((bazaar_layout ? 92.0 : 90.0) * sy));
        tl_x = static_cast<int>(std::lround((bazaar_layout ? 384.0 : 335.0) * sx));
        tl_y = static_cast<int>(std::lround((bazaar_layout ? 270.0 : 245.0) * sy));
        // 手机端左下固定摇杆外圈与功能键覆盖至等效 1280x720 的 (x <= 390, y >= 405)，抛竿主按钮上沿圆弧覆盖 (x >= 1035, y >= 445)。
        bl_x = static_cast<int>(std::lround(390.0 * sx));
        bl_y = static_cast<int>(std::lround(405.0 * sy));
        br_x = static_cast<int>(std::lround(960.0 * sx));
        br_y = static_cast<int>(std::lround(520.0 * sy));
        cast_x = static_cast<int>(std::lround(1035.0 * sx));
        cast_y = static_cast<int>(std::lround(445.0 * sy));
    }

    for (int y = 0; y < h; ++y) {
        std::uint8_t* r = m.row(y);
        for (int x = 0; x < w; ++x) {
            if (y < top_y || (y < tl_y && x < tl_x) || (y >= bl_y && x <= bl_x) ||
                (y >= br_y && x >= br_x) || (y >= cast_y && x >= cast_x)) {
                r[x] = 0;
            }
        }
    }
    return m;
}

Image build_pond_hud_valid_mask_small(int w, int h, const CoordMapper* mapper) {
    Image m(w, h, 1, 255);
    if (w <= 0 || h <= 0) {
        return m;
    }
    int top_y = 0;
    int tl_x = 0;
    int tl_y = 0;
    int br_x = 0;
    int br_y = 0;
    int cast_x = 0;
    int cast_y = 0;
    double fw = 1280.0;
    double fh = 720.0;
    double joy_cx_full = 266.0;
    double joy_cy_full = 523.0;
    double joy_r_full = 112.0;

    if (mapper != nullptr) {
        fw = static_cast<double>(std::max(1, mapper->frame_width()));
        fh = static_cast<double>(std::max(1, mapper->frame_height()));
        const double fx = static_cast<double>(w) / fw;
        const double fy = static_cast<double>(h) / fh;
        const Rect safe = mapper->safe_rect();
        const double s = std::max(0.25, mapper->scale());

        top_y = static_cast<int>(std::lround((safe.y + 90.0 * s) * fy));
        tl_x = static_cast<int>(std::lround((safe.x + 335.0 * s) * fx));
        tl_y = static_cast<int>(std::lround((safe.y + 245.0 * s) * fy));
        br_x = static_cast<int>(std::lround((safe.right() - 320.0 * s) * fx));
        br_y = static_cast<int>(std::lround((safe.bottom() - 200.0 * s) * fy));
        cast_x = static_cast<int>(std::lround((safe.right() - 245.0 * s) * fx));
        cast_y = static_cast<int>(std::lround((safe.bottom() - 275.0 * s) * fy));
        // 对齐 coord_mapper.cpp joystick_center = {Anchor::BottomLeft, 266, -197}，按全图等比圆半径 112*s 遮罩摇杆本体。
        joy_cx_full = static_cast<double>(safe.x) + 266.0 * s;
        joy_cy_full = static_cast<double>(safe.bottom()) - 197.0 * s;
        joy_r_full = 112.0 * s;
    } else {
        const double sx = static_cast<double>(w) / 1280.0;
        const double sy = static_cast<double>(h) / 720.0;
        top_y = static_cast<int>(std::lround(90.0 * sy));
        tl_x = static_cast<int>(std::lround(335.0 * sx));
        tl_y = static_cast<int>(std::lround(245.0 * sy));
        br_x = static_cast<int>(std::lround(960.0 * sx));
        br_y = static_cast<int>(std::lround(520.0 * sy));
        cast_x = static_cast<int>(std::lround(1035.0 * sx));
        cast_y = static_cast<int>(std::lround(445.0 * sy));
    }

    const double inv_fx = fw / static_cast<double>(w);
    const double inv_fy = fh / static_cast<double>(h);
    const double px_off = (w < static_cast<int>(std::lround(fw))) ? 0.5 : 0.0;
    const double py_off = (h < static_cast<int>(std::lround(fh))) ? 0.5 : 0.0;
    const double joy_r2 = joy_r_full * joy_r_full;

    for (int y = 0; y < h; ++y) {
        std::uint8_t* r = m.row(y);
        const double py_full = (static_cast<double>(y) + py_off) * inv_fy;
        const double dy = py_full - joy_cy_full;
        const double dy2 = dy * dy;
        for (int x = 0; x < w; ++x) {
            if (y < top_y || (y < tl_y && x < tl_x) ||
                (y >= br_y && x >= br_x) || (y >= cast_y && x >= cast_x)) {
                r[x] = 0;
                continue;
            }
            const double px_full = (static_cast<double>(x) + px_off) * inv_fx;
            const double dx = px_full - joy_cx_full;
            if (dx * dx + dy2 <= joy_r2) {
                r[x] = 0;
            }
        }
    }
    return m;
}

Image upscale_water_mask(const ImageView& mask_small, int dst_w, int dst_h) {
    if (mask_small.empty() || dst_w <= 0 || dst_h <= 0) {
        return {};
    }
    if (mask_small.width() == dst_w && mask_small.height() == dst_h) {
        return Image::from_view(mask_small);
    }
    return resize(mask_small, dst_w, dst_h, InterpMode::Nearest);
}

OceanSegmentResult segment_open_ocean(const ImageView& frame_bgr,
                                      const CoordMapper* mapper) {
    OceanSegmentResult res{};
    if (frame_bgr.empty() || frame_bgr.channels() < 3) {
        return res;
    }

    const Image small = downsample_work(frame_bgr);
    const Image hsv = bgr_to_hsv(small.view());
    const Image gray = to_gray8(small.view());
    const Image valid = build_hud_valid_mask_small(kWorkW, kWorkH, /*bazaar_layout=*/false, mapper);
    const int total_valid = std::max(1, count_nonzero(valid.view()));

    Image strict_seed(kWorkW, kWorkH, 1, 0);
    int warm_ctx_cnt = 0;
    int dusk_warm_cnt = 0;
    int strong_warm_cnt = 0;
    int grass_cnt = 0;
    int true_sand_cnt = 0;
    int cool_snow_cnt = 0;

    for (int y = 0; y < kWorkH; ++y) {
        const std::uint8_t* vr = valid.row(y);
        const std::uint8_t* br = small.row(y);
        const std::uint8_t* hr = hsv.row(y);
        std::uint8_t* sr = strict_seed.row(y);
        for (int x = 0; x < kWorkW; ++x) {
            if (vr[x] == 0) continue;
            const int b = br[x * 3 + 0];
            const int g = br[x * 3 + 1];
            const int r = br[x * 3 + 2];
            const int h = hr[x * 3 + 0];
            const int s = hr[x * 3 + 1];
            const int v = hr[x * 3 + 2];
            const double rb = static_cast<double>(r) / std::max(b, 1);

            if (r - b >= 18 && r >= 70) ++warm_ctx_cnt;
            if (r - b >= 22 && r >= 75) ++dusk_warm_cnt;
            if (r - b >= 34 && r >= 90) ++strong_warm_cnt;
            if (h >= 34 && h <= 74 && s >= 75 && v >= 55 && g >= r + 8 && g >= b + 12) ++grass_cnt;
            if (h >= 12 && h <= 30 && s >= 28 && s <= 135 && v >= 125 && r >= b + 16) ++true_sand_cnt;
            // 高亮度低饱和冷灰蓝/冷紫雪地统计（用于无 ONNX 时防止雪夜/清晨冷雪地误触发黄昏暗蓝分支）。
            if (v >= 150 && s < 60 && b >= r - 6 && b >= g - 6) ++cool_snow_cnt;

            // 严格深海种子：只用高置信深海像素，避免岸边浅水混入；
            // 同时兼容日间热带高饱和青蓝深海（如 1000142997 实测 BGR=(156,144,19), H=92, S=224, R/B=0.12, B-G=12）。
            const bool std_deep_seed =
                (h >= 93 && h <= 122 && s >= 165 && v >= 32 && rb <= 0.27 && (b - g) >= 14);
            const bool tropical_deep_seed =
                (h >= 91 && h <= 122 && s >= 195 && v >= 48 && rb <= 0.24 && (b - g) >= 10);
            if (std_deep_seed || tropical_deep_seed) {
                sr[x] = 255;
            }
        }
    }

    const double warm_ctx = static_cast<double>(warm_ctx_cnt) / static_cast<double>(total_valid);
    const double dusk_warm = static_cast<double>(dusk_warm_cnt) / static_cast<double>(total_valid);
    const double strong_warm = static_cast<double>(strong_warm_cnt) / static_cast<double>(total_valid);
    const double grass_r = static_cast<double>(grass_cnt) / static_cast<double>(total_valid);
    const double true_sand_r = static_cast<double>(true_sand_cnt) / static_cast<double>(total_valid);
    const double cool_snow_r = static_cast<double>(cool_snow_cnt) / static_cast<double>(total_valid);
    res.warm_ctx_ratio = warm_ctx;

    const int strict_px = count_nonzero(strict_seed.view());
    res.strict_area_720 = static_cast<int>(std::lround(strict_px * kAreaTo720));

    double strict_med_v = 110.0;
    double strict_med_rb = 0.20;
    double strict_med_bg = 25.0;
    if (strict_px >= area_from_720(2000)) {
        compute_mask_color_stats(small.view(), hsv.view(), strict_seed.view(),
                                 strict_med_v, strict_med_rb, nullptr, nullptr, &strict_med_bg);
    }

    Image ocean(kWorkW, kWorkH, 1, 0);
    OceanLightingMode mode = OceanLightingMode::None;

    // 分支 1：基础深海 + 荧光蓝浪花剔除 + 冷夜月光草地 Laplacian 过滤。
    if (res.strict_area_720 >= 4000) {
        const double v_floor = std::clamp(strict_med_v * 0.65, 32.0, 95.0);
        const int s_min = (strict_med_v <= 110.0) ? 148 : 155;
        const double r_cap = (strict_med_v <= 110.0) ? 0.34 : 0.31;
        Image base(kWorkW, kWorkH, 1, 0);
        for (int y = 0; y < kWorkH; ++y) {
            const std::uint8_t* vr = valid.row(y);
            const std::uint8_t* br = small.row(y);
            const std::uint8_t* hr = hsv.row(y);
            std::uint8_t* dst = base.row(y);
            for (int x = 0; x < kWorkW; ++x) {
                if (vr[x] == 0) continue;
                const int b = br[x * 3 + 0];
                const int g = br[x * 3 + 1];
                const int r = br[x * 3 + 2];
                const int h = hr[x * 3 + 0];
                const int s = hr[x * 3 + 1];
                const int v = hr[x * 3 + 2];
                const double rb = static_cast<double>(r) / std::max(b, 1);
                const bool tropical_deep_px =
                    (h >= 91 && h <= 122 && s >= 190 && v >= std::max(45.0, v_floor) && rb <= 0.25 && (b - g) >= 10);
                if (!tropical_deep_px &&
                    (h < 93 || h > 122 || s < s_min || v < v_floor || rb > r_cap || (b - g) < 12)) {
                    continue;
                }
                // 剔除夜间荧光蓝浪花 (glow_surf)。
                if (strict_med_v <= 125.0 && h >= 95 && h <= 118 && s >= 140 &&
                    v >= strict_med_v + 38.0 && (b - g) >= strict_med_bg + 16.0) {
                    continue;
                }
                dst[x] = 255;
            }
        }
        ocean = clean_water_mask(base.view(), 7, 8000, 31, 28000);
        // 冷夜非暖地上下文下踢出高纹理月光草地。
        if (strict_med_v <= 125.0 && warm_ctx < 0.08 && count_nonzero(ocean.view()) > 0) {
            ocean = filter_components_custom(ocean.view(), [&](const ComponentStat& st, const std::vector<int>& pts) {
                if (st.area < area_from_720(8000)) return false;
                std::vector<double> hs, ss, bgs;
                Image comp_m(kWorkW, kWorkH, 1, 0);
                for (int idx : pts) {
                    const int px = idx % kWorkW;
                    const int py = idx / kWorkW;
                    comp_m.row(py)[px] = 255;
                    hs.push_back(hsv.row(py)[px * 3 + 0]);
                    ss.push_back(hsv.row(py)[px * 3 + 1]);
                    bgs.push_back(small.row(py)[px * 3 + 0] - small.row(py)[px * 3 + 1]);
                }
                const double mh = median(std::move(hs));
                const double ms = median(std::move(ss));
                const double mbg = median(std::move(bgs));
                if (mh < 98.0 && mbg <= 20.0 && ms < 230.0) {
                    const Image inner = erode_binary(comp_m.view(), make_rect_kernel(3, 3).view());
                    if (count_nonzero(inner.view()) >= 20 && median_laplacian_abs(gray.view(), inner.view()) >= 2.5) {
                        return false;
                    }
                }
                return true;
            });
        }
        if (count_nonzero(ocean.view()) > 0) {
            mode = OceanLightingMode::DeepOcean;
        }
    }

    // 分支 2：晴天高亮外海补回（sunny_ext）。
    if (res.strict_area_720 >= 40000 && strict_med_v >= 145.0) {
        Image sunny(kWorkW, kWorkH, 1, 0);
        const Image seed_dil = dilate_binary(strict_seed.view(), make_rect_kernel(3, 3).view());
        for (int y = 0; y < kWorkH; ++y) {
            const std::uint8_t* vr = valid.row(y);
            const std::uint8_t* br = small.row(y);
            const std::uint8_t* hr = hsv.row(y);
            std::uint8_t* dst = sunny.row(y);
            for (int x = 0; x < kWorkW; ++x) {
                if (vr[x] == 0) continue;
                const int b = br[x * 3 + 0];
                const int g = br[x * 3 + 1];
                const int r = br[x * 3 + 2];
                const int h = hr[x * 3 + 0];
                const int s = hr[x * 3 + 1];
                const int v = hr[x * 3 + 2];
                const double rb = static_cast<double>(r) / std::max(b, 1);
                if (h >= 95 && h <= 112 && s >= 148 && v >= 145 && (b - g) >= 35 && rb <= 0.36) {
                    dst[x] = 255;
                }
            }
        }
        sunny = filter_components_custom(sunny.view(), [&](const ComponentStat&, const std::vector<int>& pts) {
            for (int idx : pts) {
                if (seed_dil.row(idx / kWorkW)[idx % kWorkW] != 0) return true;
            }
            return false;
        });
        if (count_nonzero(sunny.view()) > 0) {
            ocean = clean_water_mask(or_binary(ocean.view(), sunny.view()).view(), 1, 8000, 17, 28000);
            mode = OceanLightingMode::SunnyExt;
        }
    }

    // 分支 3：暗夜/阴天远海雾霾补回。
    if (strict_med_v <= 125.0 && (res.strict_area_720 >= 2500 || warm_ctx < 0.08)) {
        Image haze(kWorkW, kWorkH, 1, 0);
        const double vmax = std::min(105.0, strict_med_v + 10.0);
        for (int y = 0; y < kWorkH; ++y) {
            const std::uint8_t* vr = valid.row(y);
            const std::uint8_t* br = small.row(y);
            const std::uint8_t* hr = hsv.row(y);
            std::uint8_t* dst = haze.row(y);
            for (int x = 0; x < kWorkW; ++x) {
                if (vr[x] == 0) continue;
                const int b = br[x * 3 + 0];
                const int g = br[x * 3 + 1];
                const int r = br[x * 3 + 2];
                const int h = hr[x * 3 + 0];
                const int s = hr[x * 3 + 1];
                const int v = hr[x * 3 + 2];
                const double rb = static_cast<double>(r) / std::max(b, 1);
                const bool muted = (h >= 93 && h <= 122 && s >= 140 && v >= 32 && rb <= 0.42 && (b - g) >= 14);
                const bool dark_haze = (h >= 100 && h <= 122 && s >= 165 && v >= 32 && v <= vmax &&
                                        rb <= 0.34 && (b - g) >= 20);
                if (muted || dark_haze) {
                    dst[x] = 255;
                }
            }
        }
        haze = clean_water_mask(haze.view(), 5, 8000, 21, 24000);
        const int before = count_nonzero(ocean.view());
        const int hz = count_nonzero(haze.view());
        if (hz > before + area_from_720(4000)) {
            ocean = or_binary(ocean.view(), haze.view());
            mode = OceanLightingMode::DarkHaze;
        }
    }

    // 分支 4：清晨翡翠 / 斜阳暖光青绿海（明确解除 B-G>=12 硬锁，允许 B-G>=-12）。
    const bool allow_warm_cyan =
        (warm_ctx >= 0.10) && (grass_r < 0.22 || (true_sand_r >= 0.08 && warm_ctx >= 0.28));
    if (allow_warm_cyan) {
        Image wc(kWorkW, kWorkH, 1, 0);
        for (int y = 0; y < kWorkH; ++y) {
            const std::uint8_t* vr = valid.row(y);
            const std::uint8_t* br = small.row(y);
            const std::uint8_t* hr = hsv.row(y);
            std::uint8_t* dst = wc.row(y);
            for (int x = 0; x < kWorkW; ++x) {
                if (vr[x] == 0) continue;
                const int b = br[x * 3 + 0];
                const int g = br[x * 3 + 1];
                const int r = br[x * 3 + 2];
                const int h = hr[x * 3 + 0];
                const int s = hr[x * 3 + 1];
                const int v = hr[x * 3 + 2];
                if (v < 52) continue;
                const double rb = static_cast<double>(r) / std::max(b, 1);
                const double rg = static_cast<double>(r) / std::max(g, 1);
                const bool wc_cyan = (h >= 87 && h <= 96 && s >= 158 && rb <= 0.40 && rg <= 0.38 && (b - g) >= -12);
                const bool wc_emerald = (h >= 78 && h <= 96 && s >= 140 && rb <= 0.45 && rg <= 0.40 && (b - r) >= 48);
                if (wc_cyan || wc_emerald) {
                    dst[x] = 255;
                }
            }
        }
        wc = clean_water_mask(wc.view(), 5, 12000, 25, 28000);
        if (count_nonzero(wc.view()) >= area_from_720(12000)) {
            const int prev = count_nonzero(ocean.view());
            ocean = or_binary(ocean.view(), wc.view());
            if (prev < area_from_720(12000) || count_nonzero(ocean.view()) > prev + area_from_720(6000)) {
                mode = OceanLightingMode::WarmCyanEmerald;
            }
        }
    }

    // 分支 5：黄昏 / 极晚霞（dusk_core / bright_dusk_core / plum_core，完全放宽 B-G>=12；
    // 排除大面积高亮冷灰蓝/冷紫雪地场景，避免清晨/雪夜小木屋旁冷蓝紫雪影误判为黄昏海面）。
    if (count_nonzero(ocean.view()) < area_from_720(20000) &&
        res.strict_area_720 < 20000 && dusk_warm >= 0.05 && cool_snow_r < 0.25) {
        Image dusk(kWorkW, kWorkH, 1, 0);
        Image bright_dusk(kWorkW, kWorkH, 1, 0);
        Image plum(kWorkW, kWorkH, 1, 0);
        for (int y = 0; y < kWorkH; ++y) {
            const std::uint8_t* vr = valid.row(y);
            const std::uint8_t* br = small.row(y);
            const std::uint8_t* hr = hsv.row(y);
            for (int x = 0; x < kWorkW; ++x) {
                if (vr[x] == 0) continue;
                const int b = br[x * 3 + 0];
                const int g = br[x * 3 + 1];
                const int r = br[x * 3 + 2];
                const int h = hr[x * 3 + 0];
                const int s = hr[x * 3 + 1];
                const int v = hr[x * 3 + 2];
                if (h >= 95 && h <= 138 && s >= 38 && s <= 155 && (b - g) >= 8 && (r - b) <= 18) {
                    if (v >= 30 && v <= 108) dusk.row(y)[x] = 255;
                    if (v >= 30 && v <= 128) bright_dusk.row(y)[x] = 255;
                }
                if (s >= 18 && s <= 105 && v >= 40 && v <= 122 &&
                    (g - b) <= 10 && (b - g) >= -10 &&
                    (r - b) >= -5 && (r - b) <= 38 &&
                    (r - g) >= 8 && (r - g) <= 35) {
                    plum.row(y)[x] = 255;
                }
            }
        }
        auto accept_dusk = [&](const ImageView& raw, int min_comp_720, bool need_border) {
            Image m = morph_close_binary(morph_open_binary(raw, 3).view(), ksize_from_720(25));
            return filter_components_custom(m.view(), [&](const ComponentStat& st, const std::vector<int>& pts) {
                if (st.area < area_from_720(min_comp_720)) return false;
                if (need_border && !component_touches_border(st, kWorkW, kWorkH, 4)) return false;
                std::vector<double> bgs;
                bgs.reserve(pts.size());
                for (int idx : pts) {
                    const int px = idx % kWorkW;
                    const int py = idx / kWorkW;
                    bgs.push_back(small.row(py)[px * 3 + 0] - small.row(py)[px * 3 + 1]);
                }
                return median(std::move(bgs)) >= 7.5;
            });
        };
        Image dc = accept_dusk(dusk.view(), 12000, false);
        if (count_nonzero(dc.view()) >= area_from_720(20000)) {
            ocean = fill_small_holes_binary(dc.view(), area_from_720(28000));
            mode = OceanLightingMode::DuskBlue;
        } else {
            Image bdc = accept_dusk(bright_dusk.view(), 20000, true);
            if (count_nonzero(bdc.view()) >= area_from_720(20000)) {
                ocean = fill_small_holes_binary(bdc.view(), area_from_720(28000));
                mode = OceanLightingMode::DuskBlue;
            } else {
                Image pm = morph_close_binary(morph_open_binary(plum.view(), 3).view(), ksize_from_720(25));
                pm = filter_components_custom(pm.view(), [&](const ComponentStat& st, const std::vector<int>& pts) {
                    if (st.area < area_from_720(25000)) return false;
                    if (!component_touches_border(st, kWorkW, kWorkH, 4)) return false;
                    return mask_v_std(hsv.view(), pts, kWorkW) <= 22.0;
                });
                if (count_nonzero(pm.view()) >= area_from_720(30000)) {
                    ocean = fill_small_holes_binary(pm.view(), area_from_720(28000));
                    mode = OceanLightingMode::PlumTwilight;
                }
            }
        }
    }

    // 分支 6：强橘红日落 / 朝霞 Gray-World 归一化（放宽至 B-G>=3）。
    if (count_nonzero(ocean.view()) < area_from_720(18000)) {
        const IlluminantEstimate est = estimate_scene_illuminant(small.view());
        if (est.is_strong_sunset) {
            const Image wb = normalize_gray_world_bgr(small.view(), &est, /*max_gain=*/2.8);
            const Image wb_hsv = bgr_to_hsv(wb.view());
            Image sun(kWorkW, kWorkH, 1, 0);
            for (int y = 0; y < kWorkH; ++y) {
                const std::uint8_t* vr = valid.row(y);
                const std::uint8_t* br = wb.row(y);
                const std::uint8_t* hr = wb_hsv.row(y);
                const std::uint8_t* orig_br = small.row(y);
                const std::uint8_t* orig_hr = hsv.row(y);
                std::uint8_t* dst = sun.row(y);
                for (int x = 0; x < kWorkW; ++x) {
                    if (vr[x] == 0) continue;
                    // 原图高亮度低饱和冷灰蓝/冷紫雪地不参与强日落白平衡海面扩展。
                    const int orig_s = orig_hr[x * 3 + 1];
                    const int orig_v = orig_hr[x * 3 + 2];
                    if (orig_v >= 150 && orig_s < 60 && orig_br[x * 3 + 0] >= orig_br[x * 3 + 2] - 6) {
                        continue;
                    }
                    const int b = br[x * 3 + 0];
                    const int g = br[x * 3 + 1];
                    const int r = br[x * 3 + 2];
                    const int h = hr[x * 3 + 0];
                    const int s = hr[x * 3 + 1];
                    const int v = hr[x * 3 + 2];
                    if (h >= 88 && h <= 128 && s >= 45 && v >= 32 && v <= 200 &&
                        (b - g) >= 3 && (b - r) >= 12) {
                        dst[x] = 255;
                    }
                }
            }
            sun = clean_water_mask(sun.view(), 5, 12000, 31, 28000);
            if (count_nonzero(sun.view()) >= area_from_720(12000)) {
                ocean = std::move(sun);
                mode = OceanLightingMode::StrongSunsetGrayWorld;
                res.used_gray_world = true;
            }
        }
    }

    // 分支 7：热带浅海 / 晴晨青绿海兜底（B-G ∈ [-38, 18]，紧贴湿沙/白浪且低频）。
    if (count_nonzero(ocean.view()) < area_from_720(18000)) {
        Image teal(kWorkW, kWorkH, 1, 0);
        Image wet_sand(kWorkW, kWorkH, 1, 0);
        Image white_foam(kWorkW, kWorkH, 1, 0);
        for (int y = 0; y < kWorkH; ++y) {
            const std::uint8_t* vr = valid.row(y);
            const std::uint8_t* br = small.row(y);
            const std::uint8_t* hr = hsv.row(y);
            for (int x = 0; x < kWorkW; ++x) {
                if (vr[x] == 0) continue;
                const int b = br[x * 3 + 0];
                const int g = br[x * 3 + 1];
                const int r = br[x * 3 + 2];
                const int h = hr[x * 3 + 0];
                const int s = hr[x * 3 + 1];
                const int v = hr[x * 3 + 2];
                const double rb = static_cast<double>(r) / std::max(b, 1);
                const double rg = static_cast<double>(r) / std::max(g, 1);
                const int bg = b - g;
                if (h >= 74 && h <= 98 && s >= 115 && v >= 74 && v <= 238 &&
                    rb <= 0.48 && rg <= 0.45 && bg >= -55 && bg <= 24) {
                    teal.row(y)[x] = 255;
                }
                if (h >= 10 && h <= 34 && s >= 25 && s <= 155 && v >= 95 && r >= b + 12) {
                    wet_sand.row(y)[x] = 255;
                }
                if (s <= 55 && v >= 195) {
                    white_foam.row(y)[x] = 255;
                }
            }
        }
        teal = clean_water_mask(teal.view(), 5, 18000, 25, 28000);
        teal = filter_components_custom(teal.view(), [&](const ComponentStat& st, const std::vector<int>& pts) {
            if (st.area < area_from_720(18000)) return false;
            std::vector<double> vs;
            vs.reserve(pts.size());
            Image cm(kWorkW, kWorkH, 1, 0);
            for (int idx : pts) {
                const int px = idx % kWorkW;
                const int py = idx / kWorkW;
                cm.row(py)[px] = 255;
                vs.push_back(hsv.row(py)[px * 3 + 2]);
            }
            const double mv = median(vs);
            const double p90v = percentile(std::move(vs), 90.0);
            if (mv < 100.0 || p90v < 110.0) return false;
            // 日间焦散网格水纹的 Laplacian 中位数实测可达 ~2.2..3.8，放宽至 4.2 防止青绿浅海被整块误杀。
            if (median_laplacian_abs(gray.view(), cm.view()) > 4.2) return false;
            const Image dil = morph_close_binary(dilate_binary(cm.view(), make_rect_kernel(9, 9).view()).view(), 3);
            int ring_cnt = 0, sand_hits = 0, foam_hits = 0;
            for (int y = 0; y < kWorkH; ++y) {
                const std::uint8_t* dr = dil.row(y);
                const std::uint8_t* cr = cm.row(y);
                const std::uint8_t* sr = wet_sand.row(y);
                const std::uint8_t* fr = white_foam.row(y);
                for (int x = 0; x < kWorkW; ++x) {
                    if (dr[x] != 0 && cr[x] == 0) {
                        ++ring_cnt;
                        if (sr[x] != 0) ++sand_hits;
                        if (fr[x] != 0) ++foam_hits;
                    }
                }
            }
            if (ring_cnt < 10) return false;
            const double sand_r = static_cast<double>(sand_hits) / static_cast<double>(ring_cnt);
            const double foam_r = static_cast<double>(foam_hits) / static_cast<double>(ring_cnt);
            return sand_r >= 0.06 && foam_r >= 0.04;
        });
        if (count_nonzero(teal.view()) >= area_from_720(18000)) {
            ocean = std::move(teal);
            mode = OceanLightingMode::TropicalTeal;
        }
    }

    // 分支 7b：日间/夜间亮青绿色赶海浅滩外海（实测夜间 RGB≈(64,147,125), H=82, S=144, V=147, G>B>R）。
    // 站在赶海浅滩涉水时水波焦散纹理略高且白浪稀疏，用边缘连通大面积 + 低草/低雪双重门控补回。
    if (count_nonzero(ocean.view()) < area_from_720(18000) && grass_r < 0.20 && cool_snow_r < 0.35) {
        Image tidal(kWorkW, kWorkH, 1, 0);
        for (int y = 0; y < kWorkH; ++y) {
            const std::uint8_t* vr = valid.row(y);
            const std::uint8_t* br = small.row(y);
            const std::uint8_t* hr = hsv.row(y);
            std::uint8_t* dst = tidal.row(y);
            for (int x = 0; x < kWorkW; ++x) {
                if (vr[x] == 0) continue;
                const int b = br[x * 3 + 0];
                const int g = br[x * 3 + 1];
                const int r = br[x * 3 + 2];
                const int h = hr[x * 3 + 0];
                const int s = hr[x * 3 + 1];
                const int v = hr[x * 3 + 2];
                if (v < 85 || h < 75 || h > 94 || s < 105) continue;
                if ((g - r) < 45 || (b - r) < 35) continue;
                const double rg = static_cast<double>(r) / std::max(g, 1);
                const double rb = static_cast<double>(r) / std::max(b, 1);
                if (rg <= 0.52 && rb <= 0.62) {
                    dst[x] = 255;
                }
            }
        }
        tidal = clean_water_mask(tidal.view(), 5, 18000, 21, 28000);
        tidal = filter_components_custom(tidal.view(), [&](const ComponentStat& st, const std::vector<int>&) {
            return st.area >= area_from_720(18000) && component_touches_border(st, kWorkW, kWorkH, 4);
        });
        if (count_nonzero(tidal.view()) >= area_from_720(18000)) {
            const int pre_tidal_px = count_nonzero(ocean.view());
            res.used_tidal_branch = true;
            res.pre_tidal_mask_small = ocean.clone();
            res.pre_tidal_ocean_ratio = static_cast<double>(pre_tidal_px) / static_cast<double>(total_valid);
            ocean = or_binary(ocean.view(), tidal.view());
            mode = OceanLightingMode::TropicalTeal;
        }
    }

    // 分支 8：黄昏咖啡棕镜面海兜底（无 B-G 要求）。
    if (count_nonzero(ocean.view()) < area_from_720(18000) &&
        warm_ctx >= 0.45 && strong_warm >= 0.25) {
        Image coffee(kWorkW, kWorkH, 1, 0);
        for (int y = 0; y < kWorkH; ++y) {
            const std::uint8_t* vr = valid.row(y);
            const std::uint8_t* br = small.row(y);
            const std::uint8_t* hr = hsv.row(y);
            for (int x = 0; x < kWorkW; ++x) {
                if (vr[x] == 0) continue;
                const int b = br[x * 3 + 0];
                const int g = br[x * 3 + 1];
                const int r = br[x * 3 + 2];
                const int h = hr[x * 3 + 0];
                const int s = hr[x * 3 + 1];
                const int v = hr[x * 3 + 2];
                if ((h <= 14 || h >= 170) && s >= 65 && s <= 155 && v >= 48 && v <= 118 &&
                    (r - b) >= 18 && (r - b) <= 62 && (r - g) >= 14 && (r - g) <= 52 &&
                    (g - b) >= -6 && (g - b) <= 18) {
                    coffee.row(y)[x] = 255;
                }
            }
        }
        coffee = clean_water_mask(coffee.view(), 5, 22000, 25, 28000);
        coffee = filter_components_custom(coffee.view(), [&](const ComponentStat& st, const std::vector<int>& pts) {
            if (st.area < area_from_720(22000)) return false;
            if (!component_touches_border(st, kWorkW, kWorkH, 4)) return false;
            if (mask_v_std(hsv.view(), pts, kWorkW) > 24.0) return false;
            Image cm(kWorkW, kWorkH, 1, 0);
            for (int idx : pts) cm.row(idx / kWorkW)[idx % kWorkW] = 255;
            return median_laplacian_abs(gray.view(), cm.view()) <= 1.2;
        });
        if (count_nonzero(coffee.view()) >= area_from_720(22000)) {
            ocean = std::move(coffee);
            mode = OceanLightingMode::CoffeeMirror;
        }
    }

    const int final_px = count_nonzero(ocean.view());
    res.mask_small = std::move(ocean);
    res.mode = (final_px > 0) ? mode : OceanLightingMode::None;
    res.ocean_area_720 = static_cast<int>(std::lround(final_px * kAreaTo720));
    res.ocean_ratio = static_cast<double>(final_px) / static_cast<double>(total_valid);
    if (final_px > 0) {
        compute_mask_color_stats(small.view(), hsv.view(), res.mask_small.view(),
                                 res.med_v, res.med_r_over_b);
    }
    return res;
}

} // namespace petit
