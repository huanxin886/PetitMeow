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


namespace {

// 跨光照连通赶海浅滩补检（供黄昏晚霞、阴天、暗光等非晴天艳蓝海光照下阶段 1 冷绿松石未命中时调用）：
// - 以当前帧已确认海面掩膜（ONNX 或纯 C++ 深海）的中位色作为实时光照基准，避免写死晴天翠绿 HSV 区间；
// - 仅允许与海面同色且低亮暗的近岸浅水带 (<=28px@320w) 桥接模型低置信缝隙，暖红/亮粉干沙滩天然断路；
// - 从桥接后的海面边界向无干沙阻隔的暗橄榄/暗黄绿湿浅滩做 8-连通测地泛洪，严格隔离干沙背后的真草地（如黄星草地）；
// - ONNX 只读路径 (allow_nav_merge=false) 绝不修改 ocean/raw_deep/pier 掩膜，且全部 ROI 严格左右镜像对称。
void detect_cross_lighting_connected_tidal_flat(const ImageView& small,
                                                const ImageView& hsv,
                                                const ImageView& valid,
                                                const ImageView& obs_valid,
                                                int total_valid,
                                                int obs_total_valid,
                                                bool has_ocean_mask,
                                                bool has_pier_mask,
                                                bool allow_nav_merge,
                                                CoastalSceneSegment& out) {
    if (!has_ocean_mask) {
        return;
    }

    Image ocean_seed(kWorkW, kWorkH, 1, 0);
    std::vector<int> oc_bs;
    std::vector<int> oc_gs;
    std::vector<int> oc_rs;
    std::vector<int> oc_ss;
    std::vector<int> oc_vs;
    oc_bs.reserve(static_cast<std::size_t>(kWorkW * kWorkH / 4));
    oc_gs.reserve(static_cast<std::size_t>(kWorkW * kWorkH / 4));
    oc_rs.reserve(static_cast<std::size_t>(kWorkW * kWorkH / 4));
    oc_ss.reserve(static_cast<std::size_t>(kWorkW * kWorkH / 4));
    oc_vs.reserve(static_cast<std::size_t>(kWorkW * kWorkH / 4));

    for (int y = 0; y < kWorkH; ++y) {
        const std::uint8_t* vr = obs_valid.row(y);
        const std::uint8_t* orow = out.ocean.mask_small.row(y);
        const std::uint8_t* br = small.row(y);
        const std::uint8_t* hr = hsv.row(y);
        std::uint8_t* srow = ocean_seed.row(y);
        for (int x = 0; x < kWorkW; ++x) {
            if (vr[x] == 0 || orow[x] == 0) continue;
            srow[x] = 255;
            oc_bs.push_back(br[x * 3 + 0]);
            oc_gs.push_back(br[x * 3 + 1]);
            oc_rs.push_back(br[x * 3 + 2]);
            oc_ss.push_back(hr[x * 3 + 1]);
            oc_vs.push_back(hr[x * 3 + 2]);
        }
    }
    if (static_cast<int>(oc_bs.size()) < area_from_720(6000)) {
        return;
    }

    auto median_of = [](std::vector<int>& vals) -> int {
        const std::size_t mid = vals.size() / 2;
        std::nth_element(vals.begin(), vals.begin() + static_cast<std::ptrdiff_t>(mid), vals.end());
        return vals[mid];
    };
    const int oc_b = median_of(oc_bs);
    const int oc_g = median_of(oc_gs);
    const int oc_r = median_of(oc_rs);
    const int oc_s = median_of(oc_ss);
    const int oc_v = median_of(oc_vs);
    const int oc_rg = oc_r - oc_g;
    const int oc_br = oc_b - oc_r;

    // 仅在非晴天艳蓝海光照（黄昏暖红/暗棕海面、阴天低饱和海面或暗光/夜景海面）启用跨光照补检；
    // 晴天艳蓝海下仍严格由阶段 1 冷绿松石路径独占，确保晴天真草地零回归。
    const bool non_sunny_ocean = (oc_br < 35) || (oc_v <= 115) || (oc_s <= 125);
    if (!non_sunny_ocean) {
        return;
    }

    const std::vector<float> dist_to_ocean = compute_edt_l2(ocean_seed.view());
    if (dist_to_ocean.size() != static_cast<std::size_t>(kWorkW * kWorkH)) {
        return;
    }

    // 1. 同色近岸浅水桥接：吸收紧贴深海（<=28px@320w）且与海面中位色一致的低置信暗浅水，
    //    同时以 (R-G)<=oc_rg+6 与亮度上限硬截断暖红/亮粉干沙滩，绝不越过干沙隔离带。
    Image water_cand(kWorkW, kWorkH, 1, 0);
    std::vector<int> queue;
    queue.reserve(static_cast<std::size_t>(kWorkW * kWorkH / 3));
    Image ext_ocean(kWorkW, kWorkH, 1, 0);
    const int max_bridge_v = std::min(125, oc_v + 16);
    for (int y = 0; y < kWorkH; ++y) {
        const std::uint8_t* vr = obs_valid.row(y);
        const std::uint8_t* srow = ocean_seed.row(y);
        const std::uint8_t* prow = has_pier_mask ? out.pier_mask_small.row(y) : nullptr;
        const std::uint8_t* br = small.row(y);
        const std::uint8_t* hr = hsv.row(y);
        const float* dr = dist_to_ocean.data() + static_cast<std::size_t>(y * kWorkW);
        std::uint8_t* wrow = water_cand.row(y);
        std::uint8_t* erow = ext_ocean.row(y);
        for (int x = 0; x < kWorkW; ++x) {
            if (vr[x] == 0) continue;
            if (srow[x] != 0) {
                wrow[x] = 255;
                erow[x] = 255;
                queue.push_back(y * kWorkW + x);
                continue;
            }
            if (prow != nullptr && prow[x] != 0) continue;
            if (dr[x] > 28.0f) continue;
            const int b = br[x * 3 + 0];
            const int g = br[x * 3 + 1];
            const int r = br[x * 3 + 2];
            const int v = hr[x * 3 + 2];
            if (std::abs(r - oc_r) <= 16 && std::abs(g - oc_g) <= 14 && std::abs(b - oc_b) <= 14 &&
                (r - g) <= oc_rg + 6 && v <= max_bridge_v) {
                wrow[x] = 255;
            }
        }
    }
    for (std::size_t head = 0; head < queue.size(); ++head) {
        const int idx = queue[head];
        const int cx = idx % kWorkW;
        const int cy = idx / kWorkW;
        for (int dy = -1; dy <= 1; ++dy) {
            const int ny = cy + dy;
            if (ny < 0 || ny >= kWorkH) continue;
            const std::uint8_t* wrow = water_cand.row(ny);
            std::uint8_t* erow = ext_ocean.row(ny);
            for (int dx = -1; dx <= 1; ++dx) {
                if (dx == 0 && dy == 0) continue;
                const int nx = cx + dx;
                if (nx < 0 || nx >= kWorkW) continue;
                if (erow[nx] != 0 || wrow[nx] == 0) continue;
                erow[nx] = 255;
                queue.push_back(ny * kWorkW + nx);
            }
        }
    }

    // 2. 跨光照湿浅滩候选（暗橄榄绿/暗黄绿/暗青绿海藻滩）+ 浅滩内部同海色湿水洼（仅维系滩内连通，不跨干沙）：
    //    暖红/黄干沙滩（H<28 或 R>G+2）与高明度亮黄星标（V>152）均被硬排除，构成绝对断路器。
    Image shoal_green(kWorkW, kWorkH, 1, 0);
    Image flat_cand(kWorkW, kWorkH, 1, 0);
    const int max_puddle_v = std::min(115, oc_v + 12);
    for (int y = 0; y < kWorkH; ++y) {
        const std::uint8_t* vr = obs_valid.row(y);
        const std::uint8_t* erow = ext_ocean.row(y);
        const std::uint8_t* prow = has_pier_mask ? out.pier_mask_small.row(y) : nullptr;
        const std::uint8_t* br = small.row(y);
        const std::uint8_t* hr = hsv.row(y);
        std::uint8_t* grow = shoal_green.row(y);
        std::uint8_t* crow = flat_cand.row(y);
        for (int x = 0; x < kWorkW; ++x) {
            if (vr[x] == 0 || erow[x] != 0) continue;
            if (prow != nullptr && prow[x] != 0) continue;
            const int b = br[x * 3 + 0];
            const int g = br[x * 3 + 1];
            const int r = br[x * 3 + 2];
            const int h = hr[x * 3 + 0];
            const int s = hr[x * 3 + 1];
            const int v = hr[x * 3 + 2];
            const bool is_shoal_green =
                (h >= 28 && h <= 96 && s >= 46 && v >= 42 && v <= 152 && g >= r - 2 &&
                 ((g >= b + 12) || (h >= 68 && b >= r + 10 && g >= r + 10)));
            if (is_shoal_green) {
                grow[x] = 255;
                crow[x] = 255;
                continue;
            }
            const bool is_wet_puddle =
                (std::abs(r - oc_r) <= 14 && std::abs(g - oc_g) <= 12 && std::abs(b - oc_b) <= 12 &&
                 (r - g) <= oc_rg + 6 && v <= max_puddle_v);
            if (is_wet_puddle) {
                crow[x] = 255;
            }
        }
    }

    // 3. 计算与扩展海面 5x5 邻域直接接壤的湿浅滩种子，并按 8-连通分量筛选（要求实面积>=6000@720p 且实贴边>=25px）。
    Image seed_mask(kWorkW, kWorkH, 1, 0);
    for (int y = 0; y < kWorkH; ++y) {
        const std::uint8_t* grow = shoal_green.row(y);
        std::uint8_t* srow = seed_mask.row(y);
        const int y0 = std::max(0, y - 2);
        const int y1 = std::min(kWorkH - 1, y + 2);
        for (int x = 0; x < kWorkW; ++x) {
            if (grow[x] == 0) continue;
            const int x0 = std::max(0, x - 2);
            const int x1 = std::min(kWorkW - 1, x + 2);
            bool touches_ocean = false;
            for (int yy = y0; yy <= y1 && !touches_ocean; ++yy) {
                const std::uint8_t* erow = ext_ocean.row(yy);
                for (int xx = x0; xx <= x1; ++xx) {
                    if (erow[xx] != 0) {
                        touches_ocean = true;
                        break;
                    }
                }
            }
            if (touches_ocean) {
                srow[x] = 255;
            }
        }
    }

    Image tidal_clean(kWorkW, kWorkH, 1, 0);
    std::vector<std::uint8_t> visited(static_cast<std::size_t>(kWorkW * kWorkH), 0);
    std::vector<int> comp_pts;
    comp_pts.reserve(4096);
    const int min_comp_olive_px = area_from_720(6000);
    for (int y = 0; y < kWorkH; ++y) {
        const std::uint8_t* srow = seed_mask.row(y);
        for (int x = 0; x < kWorkW; ++x) {
            const int start_idx = y * kWorkW + x;
            if (srow[x] == 0 || visited[static_cast<std::size_t>(start_idx)] != 0) continue;
            comp_pts.clear();
            visited[static_cast<std::size_t>(start_idx)] = 1;
            comp_pts.push_back(start_idx);
            int comp_olive = 0;
            int comp_contact = 0;
            for (std::size_t head = 0; head < comp_pts.size(); ++head) {
                const int idx = comp_pts[head];
                const int cx = idx % kWorkW;
                const int cy = idx / kWorkW;
                if (shoal_green.row(cy)[cx] != 0) ++comp_olive;
                if (seed_mask.row(cy)[cx] != 0) ++comp_contact;
                for (int dy = -1; dy <= 1; ++dy) {
                    const int ny = cy + dy;
                    if (ny < 0 || ny >= kWorkH) continue;
                    const std::uint8_t* crow = flat_cand.row(ny);
                    for (int dx = -1; dx <= 1; ++dx) {
                        if (dx == 0 && dy == 0) continue;
                        const int nx = cx + dx;
                        if (nx < 0 || nx >= kWorkW) continue;
                        const int nidx = ny * kWorkW + nx;
                        if (visited[static_cast<std::size_t>(nidx)] != 0 || crow[nx] == 0) continue;
                        visited[static_cast<std::size_t>(nidx)] = 1;
                        comp_pts.push_back(nidx);
                    }
                }
            }
            if (comp_olive >= min_comp_olive_px && comp_contact >= 25) {
                for (int idx : comp_pts) {
                    tidal_clean.row(idx / kWorkW)[idx % kWorkW] = 255;
                }
            }
        }
    }

    // 在严格对称的 obs_valid 与居中脚部 ROI 内统计连通浅滩覆盖度，杜绝左右 HUD 偏置。
    const int fx0 = std::clamp(static_cast<int>(std::lround(kWorkW * 0.36)), 0, kWorkW - 1);
    const int fx1 = std::clamp(static_cast<int>(std::lround(kWorkW * 0.64)), fx0 + 1, kWorkW);
    const int fy0 = std::clamp(static_cast<int>(std::lround(kWorkH * 0.44)), 0, kWorkH - 1);
    const int fy1 = std::clamp(static_cast<int>(std::lround(kWorkH * 0.76)), fy0 + 1, kWorkH);
    int olive_tidal_px = 0;
    int feet_valid = 0;
    int feet_olive = 0;
    for (int y = 0; y < kWorkH; ++y) {
        const std::uint8_t* vr = obs_valid.row(y);
        const std::uint8_t* tr = tidal_clean.row(y);
        const std::uint8_t* gr = shoal_green.row(y);
        const bool in_fy = (y >= fy0 && y < fy1);
        for (int x = 0; x < kWorkW; ++x) {
            if (vr[x] == 0) continue;
            const bool is_olv_tidal = (tr[x] != 0 && gr[x] != 0);
            if (is_olv_tidal) ++olive_tidal_px;
            if (in_fy && x >= fx0 && x < fx1) {
                ++feet_valid;
                if (is_olv_tidal) ++feet_olive;
            }
        }
    }
    if (olive_tidal_px <= 0) {
        return;
    }

    // ONNX 只读路径下从最终浅滩掩膜中扣除已属模型海面与 HUD 屏蔽区的像素，避免重叠双计。
    if (!allow_nav_merge) {
        for (int y = 0; y < kWorkH; ++y) {
            const std::uint8_t* orow = out.ocean.mask_small.row(y);
            const std::uint8_t* vr = valid.row(y);
            std::uint8_t* trow = tidal_clean.row(y);
            for (int x = 0; x < kWorkW; ++x) {
                if (vr[x] == 0 || orow[x] != 0) {
                    trow[x] = 0;
                }
            }
        }
    }

    const int tidal_px = count_nonzero(tidal_clean.view());
    if (tidal_px <= 0) {
        return;
    }

    const double olive_ratio = static_cast<double>(olive_tidal_px) / static_cast<double>(obs_total_valid);
    const double feet_olive_ratio =
        (feet_valid > 0) ? (static_cast<double>(feet_olive) / static_cast<double>(feet_valid)) : 0.0;
    const double full_tidal_ratio = static_cast<double>(tidal_px) / static_cast<double>(total_valid);
    // 实拍护城河：端点 A 礁石旁窄绿水带 olive_ratio <= 0.113，而真实黄昏海葵浅滩 olive_ratio >= 0.230 且脚下覆盖高。
    const bool on_flat =
        (olive_ratio >= 0.16 && feet_olive_ratio >= 0.20) ||
        (olive_ratio >= 0.24 && feet_olive_ratio >= 0.10);

    out.tidal_mask_small = std::move(tidal_clean);
    // 仅当确实踏滩或存在宽阔连通浅滩 (>=16%) 时上报 tidal_ratio / on_tidal_flat，
    // 防止普通沙滩/大礁石旁 3%~11% 的窄近岸浅水误拉高 tidal_ratio 触发误回切。
    if (on_flat || olive_ratio >= 0.16) {
        out.tidal_ratio = full_tidal_ratio;
        out.on_tidal_flat = on_flat;
    }
}

// 独立像素级识别夜间青绿星草内陆（不受 ONNX 将青绿星草误判为深海的循环屏蔽影响）：
// 必须同时满足：
// 1) 无真实高饱和深海蓝锚点（H∈[94,116], S>=215, V>=115, B>=G+10, B>=R+40 占比 < 3%）；
// 2) 大片青绿星草底色（H∈[72,95], S>=78, V∈[45,155], G-R>=18, B-R>=18 占比 >= 22%）；
// 3) 排除居中角色圆与对称底角 HUD 后存在显著暖黄五角星斑（占比 >= 1.2% 或最大连通块 >= 45 px）。
bool is_night_star_grass_inland_raw(const ImageView& small,
                                    const ImageView& hsv,
                                    const ImageView& pier_mask) {
    if (small.empty() || hsv.empty()) {
        return false;
    }
    const bool has_pier = (!pier_mask.empty() && pier_mask.width() == kWorkW && pier_mask.height() == kWorkH);
    constexpr int kAvatarCx = kWorkW / 2;
    constexpr int kAvatarCy = 98;
    constexpr int kAvatarR2 = 22 * 22;

    std::vector<std::uint8_t> star_mask(static_cast<std::size_t>(kWorkW * kWorkH), 0);
    int valid_cnt = 0;
    int deep_blue_cnt = 0;
    int true_blue_sea_cnt = 0;
    int night_teal_cnt = 0;
    int pure_grass_cnt = 0;
    int star_cnt = 0;
    for (int y = 24; y < kWorkH; ++y) {
        const std::uint8_t* br = small.row(y);
        const std::uint8_t* hr = hsv.row(y);
        const std::uint8_t* prow = has_pier ? pier_mask.row(y) : nullptr;
        const int dy = y - kAvatarCy;
        for (int x = 0; x < kWorkW; ++x) {
            if ((x < 96 || x >= kWorkW - 96) && y >= 130) continue;
            if (prow != nullptr && prow[x] != 0) continue;
            ++valid_cnt;
            const int b = br[x * 3 + 0];
            const int g = br[x * 3 + 1];
            const int r = br[x * 3 + 2];
            const int h = hr[x * 3 + 0];
            const int s = hr[x * 3 + 1];
            const int v = hr[x * 3 + 2];
            if (h >= 94 && h <= 116 && s >= 215 && v >= 115 && (b - g) >= 10 && (b - r) >= 40) {
                ++deep_blue_cnt;
            }
            if (h >= 92 && h <= 135 && s >= 20 && v >= 40 && (b - r) >= 10) {
                ++true_blue_sea_cnt;
            }
            if (h >= 72 && h <= 95 && s >= 78 && v >= 45 && v <= 155 && (g - r) >= 18 && (b - r) >= 18) {
                ++night_teal_cnt;
            }
            if (h >= 34 && h <= 82 && s >= 65 && v >= 45 && (g - r) >= 8 && (g - b) >= 10) {
                ++pure_grass_cnt;
            }
            const int dx = x - kAvatarCx;
            if (dx * dx + dy * dy <= kAvatarR2) continue;
            if (h >= 18 && h <= 40 && s >= 70 && v >= 105 &&
                r >= 105 && g >= 95 && (r - b) >= 24 && (g - b) >= 22 &&
                (r - g) >= -22 && (r - g) <= 36) {
                star_mask[static_cast<std::size_t>(y * kWorkW + x)] = 255;
                ++star_cnt;
            }
        }
    }
    if (valid_cnt < 60) {
        return false;
    }
    const double deep_blue_ratio = static_cast<double>(deep_blue_cnt) / static_cast<double>(valid_cnt);
    if (deep_blue_ratio >= 0.03) {
        return false;
    }
    const double pure_grass_ratio = static_cast<double>(pure_grass_cnt) / static_cast<double>(valid_cnt);
    const double true_blue_sea_ratio = static_cast<double>(true_blue_sea_cnt) / static_cast<double>(valid_cnt);
    // R126: 无真实蓝海锚点且大片纯绿草地（G 显著高于 R/B，无需依赖暖黄星斑），
    // 直接确认误入内陆草地并清零 ONNX 误分割的假海面/浅滩掩膜（实测纯草地 pure_grass=88%、true_blue_sea=6.7%，
    // 真海/浅滩帧 true_blue_sea=51%~62%）。
    if (pure_grass_ratio >= 0.45 && true_blue_sea_ratio < 0.12) {
        return true;
    }
    const double night_teal_ratio = static_cast<double>(night_teal_cnt) / static_cast<double>(valid_cnt);
    if (night_teal_ratio < 0.22) {
        return false;
    }
    const double star_ratio = static_cast<double>(star_cnt) / static_cast<double>(valid_cnt);
    if (star_ratio >= 0.012) {
        return true;
    }
    if (star_cnt < 45) {
        return false;
    }
    std::vector<std::uint8_t> vis(static_cast<std::size_t>(kWorkW * kWorkH), 0);
    std::vector<int> q;
    q.reserve(256);
    for (int y = 24; y < kWorkH; ++y) {
        for (int x = 0; x < kWorkW; ++x) {
            const int start = y * kWorkW + x;
            if (star_mask[static_cast<std::size_t>(start)] == 0 || vis[static_cast<std::size_t>(start)] != 0) continue;
            q.clear();
            q.push_back(start);
            vis[static_cast<std::size_t>(start)] = 1;
            for (std::size_t qi = 0; qi < q.size(); ++qi) {
                const int cur = q[qi];
                const int cx = cur % kWorkW;
                const int cy = cur / kWorkW;
                for (int ddy = -1; ddy <= 1; ++ddy) {
                    const int ny = cy + ddy;
                    if (ny < 24 || ny >= kWorkH) continue;
                    for (int ddx = -1; ddx <= 1; ++ddx) {
                        const int nx = cx + ddx;
                        if (nx < 0 || nx >= kWorkW) continue;
                        const int ni = ny * kWorkW + nx;
                        if (vis[static_cast<std::size_t>(ni)] == 0 && star_mask[static_cast<std::size_t>(ni)] != 0) {
                            vis[static_cast<std::size_t>(ni)] = 1;
                            q.push_back(ni);
                        }
                    }
                }
            }
            if (static_cast<int>(q.size()) >= 45) {
                return true;
            }
        }
    }
    return false;
}

// 识别夜间青绿星草内陆（如林间/星草谷）：仅在无真实深海锚点时生效，
// 依靠「大片青绿草坪底色 + 排除居中角色圆与对称底角 HUD 后的暖黄五角星斑连通块」与海葵浅滩严格分离。
bool is_night_star_grass_inland(const ImageView& small,
                                const ImageView& hsv,
                                const ImageView& /*hud_valid*/,
                                const ImageView& ocean_mask,
                                const ImageView& pier_mask,
                                double raw_deep_ocean_ratio) {
    if (small.empty() || hsv.empty()) {
        return false;
    }
    if (raw_deep_ocean_ratio >= 0.015) {
        return is_night_star_grass_inland_raw(small, hsv, pier_mask);
    }
    const bool has_ocean = (!ocean_mask.empty() && ocean_mask.width() == kWorkW && ocean_mask.height() == kWorkH);
    const bool has_pier = (!pier_mask.empty() && pier_mask.width() == kWorkW && pier_mask.height() == kWorkH);
    constexpr int kAvatarCx = kWorkW / 2;
    constexpr int kAvatarCy = 98;
    constexpr int kAvatarR2 = 22 * 22;

    std::vector<std::uint8_t> star_mask(static_cast<std::size_t>(kWorkW * kWorkH), 0);
    int valid_non_water = 0;
    int night_teal_cnt = 0;
    int star_cnt = 0;
    // 严格使用左右镜像对称的有效观测域（仅屏蔽顶部 24 行 HUD、对称底角摇杆/疾跑钮区与居中角色剪影），
    // 避免左侧非对称备忘录挖空造成 L/R 镜像结果不一致。
    for (int y = 24; y < kWorkH; ++y) {
        const std::uint8_t* br = small.row(y);
        const std::uint8_t* hr = hsv.row(y);
        const std::uint8_t* orow = has_ocean ? ocean_mask.row(y) : nullptr;
        const std::uint8_t* prow = has_pier ? pier_mask.row(y) : nullptr;
        const int dy = y - kAvatarCy;
        for (int x = 0; x < kWorkW; ++x) {
            if ((x < 96 || x >= kWorkW - 96) && y >= 130) continue;
            if (orow != nullptr && orow[x] != 0) continue;
            if (prow != nullptr && prow[x] != 0) continue;
            ++valid_non_water;
            const int b = br[x * 3 + 0];
            const int g = br[x * 3 + 1];
            const int r = br[x * 3 + 2];
            const int h = hr[x * 3 + 0];
            const int s = hr[x * 3 + 1];
            const int v = hr[x * 3 + 2];
            if (h >= 72 && h <= 98 && s >= 78 && v >= 45 && v <= 150 && (g - r) >= 18 && (b - r) >= 18) {
                ++night_teal_cnt;
            }
            const int dx = x - kAvatarCx;
            if (dx * dx + dy * dy <= kAvatarR2) continue;
            if (h >= 18 && h <= 40 && s >= 70 && v >= 105 &&
                r >= 105 && g >= 95 && (r - b) >= 24 && (g - b) >= 22 &&
                (r - g) >= -22 && (r - g) <= 36) {
                star_mask[static_cast<std::size_t>(y * kWorkW + x)] = 255;
                ++star_cnt;
            }
        }
    }
    if (valid_non_water < 60) {
        return false;
    }
    const double night_teal_ratio = static_cast<double>(night_teal_cnt) / static_cast<double>(valid_non_water);
    if (night_teal_ratio < 0.22) {
        return false;
    }
    const double star_ratio = static_cast<double>(star_cnt) / static_cast<double>(valid_non_water);
    if (star_ratio >= 0.008) {
        return true;
    }
    if (star_cnt < 45) {
        return false;
    }
    std::vector<std::uint8_t> vis(static_cast<std::size_t>(kWorkW * kWorkH), 0);
    std::vector<int> q;
    q.reserve(256);
    for (int y = 24; y < kWorkH; ++y) {
        for (int x = 0; x < kWorkW; ++x) {
            const int start = y * kWorkW + x;
            if (star_mask[static_cast<std::size_t>(start)] == 0 || vis[static_cast<std::size_t>(start)] != 0) continue;
            q.clear();
            q.push_back(start);
            vis[static_cast<std::size_t>(start)] = 1;
            for (std::size_t qi = 0; qi < q.size(); ++qi) {
                const int cur = q[qi];
                const int cx = cur % kWorkW;
                const int cy = cur / kWorkW;
                for (int ddy = -1; ddy <= 1; ++ddy) {
                    const int ny = cy + ddy;
                    if (ny < 24 || ny >= kWorkH) continue;
                    for (int ddx = -1; ddx <= 1; ++ddx) {
                        const int nx = cx + ddx;
                        if (nx < 0 || nx >= kWorkW) continue;
                        const int ni = ny * kWorkW + nx;
                        if (vis[static_cast<std::size_t>(ni)] == 0 && star_mask[static_cast<std::size_t>(ni)] != 0) {
                            vis[static_cast<std::size_t>(ni)] = 1;
                            q.push_back(ni);
                        }
                    }
                }
            }
            if (static_cast<int>(q.size()) >= 45) {
                return true;
            }
        }
    }
    return false;
}

// 检测与海面连通的赶海浅滩（同时服务 ONNX 与纯 C++ 回退路径）：
// - allow_nav_merge=false（ONNX 路径）严格只填充 tidal_mask_small / tidal_ratio / on_tidal_flat，
//   绝不修改模型产出的 ocean.mask_small / raw_deep_mask_small / pier_mask_small；
// - 阶段 1/2 识别晴天冷青绿/绿松石浅水与连续翠绿海葵浅滩（暖干沙滩天然阻断，隔沙真草地与夜间星草内陆 0 误豁免）；
// - 阶段 1 未命中且处于黄昏/阴天/暗光海面时，自动转入跨光照连通浅滩补检；
// - 全部像素与 ROI 严格左右对称（L<->R 镜像等价）。
void detect_connected_tidal_flat(const ImageView& small,
                                 const ImageView& hsv,
                                 const ImageView& valid,
                                 double grass_r,
                                 double cool_snow_r,
                                 bool allow_nav_merge,
                                 CoastalSceneSegment& out) {
    const int total_valid = std::max(1, count_nonzero(valid));
    const bool has_ocean_mask = (!out.ocean.mask_small.empty() &&
                                 out.ocean.mask_small.width() == kWorkW &&
                                 out.ocean.mask_small.height() == kWorkH);
    const bool has_pier_mask = (!out.pier_mask_small.empty() &&
                                out.pier_mask_small.width() == kWorkW &&
                                out.pier_mask_small.height() == kWorkH);
    const int ocean_px = has_ocean_mask ? count_nonzero(out.ocean.mask_small.view()) : 0;
    const bool has_ocean_already = (ocean_px >= area_from_720(6000));
    if (cool_snow_r >= 0.35) {
        return;
    }
    if (out.raw_deep_ocean_ratio < 0.015 &&
        is_night_star_grass_inland(small, hsv, valid,
                                   has_ocean_mask ? out.ocean.mask_small.view() : ImageView{},
                                   has_pier_mask ? out.pier_mask_small.view() : ImageView{},
                                   out.raw_deep_ocean_ratio)) {
        return;
    }
    const bool high_grass_without_ocean = (!has_ocean_already && grass_r >= 0.24);

    // ONNX 只读路径使用严格左右对称的观测掩膜（仅屏蔽顶部 12% 顶栏），避免左侧非对称 HUD 挖空割裂左海与绿松石浅滩的连通性；
    // 真实 UI 图标本身呈白/灰/暖棕色，不会落入冷绿松石浅水色域。
    Image sym_valid;
    if (!allow_nav_merge) {
        sym_valid = Image(kWorkW, kWorkH, 1, 255);
        const int top_cut = std::clamp(static_cast<int>(std::lround(kWorkH * 0.12)), 0, kWorkH);
        for (int y = 0; y < top_cut; ++y) {
            std::fill_n(sym_valid.row(y), kWorkW, std::uint8_t{0});
        }
    }
    const ImageView obs_valid = (!allow_nav_merge && !sym_valid.empty()) ? sym_valid.view() : valid;
    const int obs_total_valid = std::max(1, count_nonzero(obs_valid));

    Image tidal_raw(kWorkW, kWorkH, 1, 0);
    for (int y = 0; y < kWorkH; ++y) {
        const std::uint8_t* vr = obs_valid.row(y);
        const std::uint8_t* br = small.row(y);
        const std::uint8_t* hr = hsv.row(y);
        const std::uint8_t* prow = has_pier_mask ? out.pier_mask_small.row(y) : nullptr;
        std::uint8_t* dst = tidal_raw.row(y);
        for (int x = 0; x < kWorkW; ++x) {
            if (vr[x] == 0) continue;
            if (prow != nullptr && prow[x] != 0) continue;
            const int b = br[x * 3 + 0];
            const int g = br[x * 3 + 1];
            const int r = br[x * 3 + 2];
            const int h = hr[x * 3 + 0];
            const int s = hr[x * 3 + 1];
            const int v = hr[x * 3 + 2];
            if (h < 72 || h > 98 || s < 78 || v < 64) continue;
            const double rg = static_cast<double>(r) / std::max(g, 1);
            const double rb = static_cast<double>(r) / std::max(b, 1);
            const bool bright_emerald =
                (h >= 75 && h <= 96 && s >= 100 && v >= 78 &&
                 (g - r) >= 34 && (b - r) >= 24 && rg <= 0.54 && rb <= 0.66);
            const bool mottled_tidal =
                (h >= 78 && h <= 96 && s >= 105 && v >= 64 && v <= 138 &&
                 (g - r) >= 26 && (b - r) >= 24 && rg <= 0.56 && rb <= 0.65 && (b - g) <= 12);
            const bool wet_emerald =
                (v >= 95 && s >= 78 && (g - r) >= 22 && (b - r) >= 18 &&
                 rg <= 0.68 && rb <= 0.74 && g >= (b - 8));
            if (bright_emerald || mottled_tidal || wet_emerald) {
                dst[x] = 255;
            }
        }
    }

    const int min_turq_area_720 = allow_nav_merge ? 7500 : 6000;
    if (count_nonzero(tidal_raw.view()) < area_from_720(min_turq_area_720)) {
        if (has_ocean_already) {
            detect_cross_lighting_connected_tidal_flat(small, hsv, valid, obs_valid, total_valid, obs_total_valid,
                                                       has_ocean_mask, has_pier_mask, allow_nav_merge, out);
        }
        return;
    }

    Image tidal_clean = clean_water_mask(tidal_raw.view(), 5, min_turq_area_720, 19, 24000);
    // 仅在存在真实大面积海面锚点 (>=6000px@720p) 时按海面 EDT 约束连通，避免 10~20px 零星噪点阻断海葵浅滩识别。
    const std::vector<float> dist_to_ocean =
        (has_ocean_mask && has_ocean_already) ? compute_edt_l2(out.ocean.mask_small.view()) : std::vector<float>{};
    const bool has_ocean_edt = (dist_to_ocean.size() == static_cast<std::size_t>(kWorkW * kWorkH));
    tidal_clean = filter_components_custom(
        tidal_clean.view(), [&](const ComponentStat& st, const std::vector<int>& pts) {
            if (st.area < area_from_720(min_turq_area_720)) return false;
            if (has_ocean_edt) {
                const float max_dist = allow_nav_merge ? 5.0f : 10.0f;
                for (int idx : pts) {
                    if (dist_to_ocean[static_cast<std::size_t>(idx)] <= max_dist) {
                        return true;
                    }
                }
                return false;
            }
            return out.raw_deep_ocean_ratio < 0.12 &&
                   st.area >= area_from_720(10000) &&
                   component_touches_border(st, kWorkW, kWorkH, 5);
        });

    const int turq_px = count_nonzero(tidal_clean.view());
    if (turq_px <= 0) {
        if (has_ocean_already) {
            detect_cross_lighting_connected_tidal_flat(small, hsv, valid, obs_valid, total_valid, obs_total_valid,
                                                       has_ocean_mask, has_pier_mask, allow_nav_merge, out);
        }
        return;
    }

    const double turq_ratio = static_cast<double>(turq_px) / static_cast<double>(obs_total_valid);
    // 无深海锚点且绿色占比高 (>=24%) 时（如晴天宽海葵浅滩深海暂滑出画外），必须确认存在贴屏边大片强青蓝浅水种子
    // (>=10k 且占比 >=8%) 才允许进入阶段 2 冷翠过渡带泛洪；纯内陆草坪/村庄在此早退，零误豁免。
    if (high_grass_without_ocean && turq_ratio < 0.08) {
        return;
    }
    int main_grown_flat_px = 0;
    int grown_flat_px = 0;

    // 阶段 2：当存在与海面连通的宽绿松石浅水带 (>=8%) 且存在冷翡翠藻类过渡带 (>=3.2%，或超宽浅水带 >=16% 且 >=2.5%) 时，
    // 从绿松石浅水种子向连续无干沙阻隔的亮翠绿/黄绿海葵浅滩做 8-连通测地泛洪。
    if (turq_ratio >= 0.08) {
        Image flat_cand(kWorkW, kWorkH, 1, 0);
        int cool_emerald_px = 0;
        for (int y = 0; y < kWorkH; ++y) {
            const std::uint8_t* vr = obs_valid.row(y);
            const std::uint8_t* br = small.row(y);
            const std::uint8_t* hr = hsv.row(y);
            const std::uint8_t* orow = has_ocean_mask ? out.ocean.mask_small.row(y) : nullptr;
            const std::uint8_t* prow = has_pier_mask ? out.pier_mask_small.row(y) : nullptr;
            const std::uint8_t* trow = tidal_clean.row(y);
            std::uint8_t* crow = flat_cand.row(y);
            for (int x = 0; x < kWorkW; ++x) {
                if (vr[x] == 0) continue;
                const bool in_ocean = (orow != nullptr && orow[x] != 0);
                const bool in_pier = (prow != nullptr && prow[x] != 0);
                const int b = br[x * 3 + 0];
                const int g = br[x * 3 + 1];
                const int r = br[x * 3 + 2];
                const int h = hr[x * 3 + 0];
                const int s = hr[x * 3 + 1];
                const int v = hr[x * 3 + 2];
                const bool is_cool_emerald =
                    (!in_ocean && !in_pier &&
                     h >= 60 && h <= 82 && s >= 62 && v >= 58 && (g - r) >= 18 && (b - r) >= 4 && g >= b + 4);
                if (is_cool_emerald) {
                    ++cool_emerald_px;
                }
                if (trow[x] != 0) {
                    crow[x] = 255;
                    continue;
                }
                if (in_ocean || in_pier) continue;
                if (is_cool_emerald) {
                    crow[x] = 255;
                    continue;
                }
                // 与浅水无缝相连的亮翠绿/黄绿海藻浅滩：必须由暖干沙天然断路，绝不越过干沙滩蔓延至内陆草坪。
                const bool is_seaweed_flat =
                    (h >= 40 && h <= 72 && s >= 55 && v >= 68 && g >= r + 8 && g >= b + 8);
                if (is_seaweed_flat) {
                    crow[x] = 255;
                }
            }
        }

        const double cool_emerald_ratio = static_cast<double>(cool_emerald_px) / static_cast<double>(obs_total_valid);
        if (cool_emerald_ratio >= 0.032 || (turq_ratio >= 0.16 && cool_emerald_ratio >= 0.025)) {
            std::vector<int> queue;
            queue.reserve(static_cast<std::size_t>(kWorkW * kWorkH / 4));
            std::vector<std::uint8_t> visited(static_cast<std::size_t>(kWorkW * kWorkH), 0);
            for (int y = 0; y < kWorkH; ++y) {
                const std::uint8_t* trow = tidal_clean.row(y);
                for (int x = 0; x < kWorkW; ++x) {
                    if (trow[x] != 0) {
                        const int idx = y * kWorkW + x;
                        visited[static_cast<std::size_t>(idx)] = 1;
                        queue.push_back(idx);
                    }
                }
            }
            for (std::size_t head = 0; head < queue.size(); ++head) {
                const int idx = queue[head];
                const int cx = idx % kWorkW;
                const int cy = idx / kWorkW;
                for (int dy = -1; dy <= 1; ++dy) {
                    const int ny = cy + dy;
                    if (ny < 0 || ny >= kWorkH) continue;
                    const std::uint8_t* crow = flat_cand.row(ny);
                    for (int dx = -1; dx <= 1; ++dx) {
                        if (dx == 0 && dy == 0) continue;
                        const int nx = cx + dx;
                        if (nx < 0 || nx >= kWorkW) continue;
                        const int nidx = ny * kWorkW + nx;
                        if (visited[static_cast<std::size_t>(nidx)] != 0 || crow[nx] == 0) continue;
                        visited[static_cast<std::size_t>(nidx)] = 1;
                        queue.push_back(nidx);
                    }
                }
            }
            for (int y = 0; y < kWorkH; ++y) {
                std::uint8_t* trow = tidal_clean.row(y);
                for (int x = 0; x < kWorkW; ++x) {
                    if (visited[static_cast<std::size_t>(y * kWorkW + x)] != 0 && trow[x] == 0) {
                        trow[x] = 255;
                        ++main_grown_flat_px;
                    }
                }
            }
            grown_flat_px = main_grown_flat_px;

            // 阳光直射下的海藻浅滩常夹杂少量泛黄高光斑块（H∈[34,39]，刚好落在 is_seaweed_flat 下限 H=40 与
            // is_grass 下限 H=34 之间）。仅当主测地泛洪已确认连通海藻浅滩（main_grown_flat_px >= 6000px@720p）后，
            // 从已泛洪浅滩边界做严格有界（<=6 步）的 8-连通补齐吸收，消除浅滩内残余斑块导致的虚高
            // inland_grass_ratio；同时保留 g>=r+8 && g>=b+10 暖干沙硬断路与步数封顶，杜绝跨沙蔓延至内陆草坪。
            if (main_grown_flat_px >= area_from_720(6000)) {
                constexpr int kMaxSunlitHaloSteps = 6;
                std::vector<int> halo_dist(static_cast<std::size_t>(kWorkW * kWorkH), -1);
                std::vector<int> halo_q;
                halo_q.reserve(static_cast<std::size_t>(kWorkW * kWorkH / 8));
                for (int y = 0; y < kWorkH; ++y) {
                    const std::uint8_t* trow = tidal_clean.row(y);
                    for (int x = 0; x < kWorkW; ++x) {
                        if (trow[x] != 0) {
                            const int idx = y * kWorkW + x;
                            halo_dist[static_cast<std::size_t>(idx)] = 0;
                            halo_q.push_back(idx);
                        }
                    }
                }
                for (std::size_t head = 0; head < halo_q.size(); ++head) {
                    const int idx = halo_q[head];
                    const int d = halo_dist[static_cast<std::size_t>(idx)];
                    if (d >= kMaxSunlitHaloSteps) continue;
                    const int cx = idx % kWorkW;
                    const int cy = idx / kWorkW;
                    for (int dy = -1; dy <= 1; ++dy) {
                        const int ny = cy + dy;
                        if (ny < 0 || ny >= kWorkH) continue;
                        const std::uint8_t* vr = obs_valid.row(ny);
                        const std::uint8_t* br = small.row(ny);
                        const std::uint8_t* hr = hsv.row(ny);
                        const std::uint8_t* orow = has_ocean_mask ? out.ocean.mask_small.row(ny) : nullptr;
                        const std::uint8_t* prow = has_pier_mask ? out.pier_mask_small.row(ny) : nullptr;
                        for (int dx = -1; dx <= 1; ++dx) {
                            if (dx == 0 && dy == 0) continue;
                            const int nx = cx + dx;
                            if (nx < 0 || nx >= kWorkW) continue;
                            const int nidx = ny * kWorkW + nx;
                            if (halo_dist[static_cast<std::size_t>(nidx)] >= 0) continue;
                            if (vr[nx] == 0) continue;
                            if (orow != nullptr && orow[nx] != 0) continue;
                            if (prow != nullptr && prow[nx] != 0) continue;
                            const int nb = br[nx * 3 + 0];
                            const int ng = br[nx * 3 + 1];
                            const int nr = br[nx * 3 + 2];
                            const int nh = hr[nx * 3 + 0];
                            const int ns = hr[nx * 3 + 1];
                            const int nv = hr[nx * 3 + 2];
                            const bool is_sunlit_seaweed =
                                (nh >= 34 && nh <= 72 && ns >= 55 && nv >= 68 &&
                                 ng >= nr + 8 && ng >= nb + 10);
                            if (!is_sunlit_seaweed) continue;
                            halo_dist[static_cast<std::size_t>(nidx)] = d + 1;
                            halo_q.push_back(nidx);
                        }
                    }
                }
                for (int y = 0; y < kWorkH; ++y) {
                    std::uint8_t* trow = tidal_clean.row(y);
                    for (int x = 0; x < kWorkW; ++x) {
                        if (halo_dist[static_cast<std::size_t>(y * kWorkW + x)] > 0 && trow[x] == 0) {
                            trow[x] = 255;
                            ++grown_flat_px;
                        }
                    }
                }
            }
        }
    }

    if (high_grass_without_ocean && main_grown_flat_px < area_from_720(6000)) {
        return;
    }

    // ONNX 只读路径下从最终浅滩掩膜中扣除已属模型海面的像素，避免 ocean_ratio 与 tidal_ratio 重叠双计。
    if (!allow_nav_merge && has_ocean_mask) {
        for (int y = 0; y < kWorkH; ++y) {
            const std::uint8_t* orow = out.ocean.mask_small.row(y);
            const std::uint8_t* vr = valid.row(y);
            std::uint8_t* trow = tidal_clean.row(y);
            for (int x = 0; x < kWorkW; ++x) {
                if (vr[x] == 0 || orow[x] != 0) {
                    trow[x] = 0;
                }
            }
        }
    }

    const int tidal_px = count_nonzero(tidal_clean.view());
    if (tidal_px <= 0) {
        return;
    }

    // 检测角色脚下及近身周围是否正涉水站在赶海浅滩上（严格左右居中对称 ROI）。
    const int fx0 = std::clamp(static_cast<int>(std::lround(kWorkW * 0.36)), 0, kWorkW - 1);
    const int fx1 = std::clamp(static_cast<int>(std::lround(kWorkW * 0.64)), fx0 + 1, kWorkW);
    const int fy0 = std::clamp(static_cast<int>(std::lround(kWorkH * 0.44)), 0, kWorkH - 1);
    const int fy1 = std::clamp(static_cast<int>(std::lround(kWorkH * 0.76)), fy0 + 1, kWorkH);
    int feet_valid = 0;
    int feet_tidal = 0;
    for (int y = fy0; y < fy1; ++y) {
        const std::uint8_t* vr = valid.row(y);
        const std::uint8_t* tr = tidal_clean.row(y);
        for (int x = fx0; x < fx1; ++x) {
            if (vr[x] == 0) continue;
            ++feet_valid;
            if (tr[x] != 0) ++feet_tidal;
        }
    }
    const double feet_tidal_ratio =
        (feet_valid > 0) ? (static_cast<double>(feet_tidal) / static_cast<double>(feet_valid)) : 0.0;
    const double full_tidal_ratio = static_cast<double>(tidal_px) / static_cast<double>(total_valid);
    const double grown_flat_ratio = static_cast<double>(grown_flat_px) / static_cast<double>(total_valid);
    const bool on_flat =
        (feet_tidal_ratio >= 0.15) || (full_tidal_ratio >= 0.20 && feet_tidal_ratio >= 0.06);

    out.tidal_mask_small = std::move(tidal_clean);
    // ONNX 路径下若仅为普通干沙滩旁的一条窄青浪带（脚下未踏滩且无大片连通海藻浅滩），
    // 保留 tidal_mask_small 供草地统计剔除浅水，但避免虚高 tidal_ratio 误触发干沙滩侧的浅滩拉回。
    if (allow_nav_merge || on_flat || grown_flat_ratio >= 0.05) {
        out.tidal_ratio = full_tidal_ratio;
        out.on_tidal_flat = on_flat;
    }

    if (allow_nav_merge && out.raw_deep_ocean_ratio < 0.03 && !out.on_tidal_flat) {
        const int prev_px = out.ocean.mask_small.empty() ? 0 : count_nonzero(out.ocean.mask_small.view());
        Image merged_nav = out.ocean.mask_small.empty()
                               ? out.tidal_mask_small.clone()
                               : or_binary(out.ocean.mask_small.view(), out.tidal_mask_small.view());
        const int nav_px = count_nonzero(merged_nav.view());
        if (nav_px > prev_px) {
            out.ocean.mask_small = std::move(merged_nav);
            out.ocean.ocean_area_720 = static_cast<int>(std::lround(nav_px * kAreaTo720));
            out.ocean.ocean_ratio = static_cast<double>(nav_px) / static_cast<double>(total_valid);
            if (out.ocean.mode == OceanLightingMode::None) {
                out.ocean.mode = OceanLightingMode::WarmCyanEmerald;
            }
            if (out.raw_deep_ocean_ratio < 0.015) {
                out.used_tidal_fallback = true;
            }
        }
    }
}

void refine_nearshore_and_tidal_masks(const ImageView& frame_bgr,
                                      const CoordMapper* mapper,
                                      CoastalSceneSegment& out) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3 ||
        out.ocean.mask_small.empty() ||
        out.ocean.mask_small.width() != kWorkW ||
        out.ocean.mask_small.height() != kWorkH) {
        return;
    }

    const Image small = downsample_work(frame_bgr);
    if (small.empty()) return;
    const Image hsv = bgr_to_hsv(small.view());
    const Image valid = build_hud_valid_mask_small(kWorkW, kWorkH, /*bazaar_layout=*/false, mapper);
    const int total_valid = std::max(1, count_nonzero(valid.view()));

    int warm_ctx_cnt = 0;
    int grass_cnt = 0;
    int cool_snow_cnt = 0;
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
            if (r - b >= 18 && r >= 70) ++warm_ctx_cnt;
            if (h >= 34 && h <= 74 && s >= 75 && v >= 55 && g >= r + 8 && g >= b + 12) ++grass_cnt;
            if (v >= 150 && s < 60 && b >= r - 6 && b >= g - 6) ++cool_snow_cnt;
        }
    }
    const double warm_ctx = static_cast<double>(warm_ctx_cnt) / static_cast<double>(total_valid);
    const double grass_r = static_cast<double>(grass_cnt) / static_cast<double>(total_valid);
    const double cool_snow_r = static_cast<double>(cool_snow_cnt) / static_cast<double>(total_valid);

    const Image deep_anchor_owned =
        (!out.raw_deep_mask_small.empty() && count_nonzero(out.raw_deep_mask_small.view()) > 0)
            ? out.raw_deep_mask_small.clone()
            : out.ocean.mask_small.clone();
    const ImageView deep_anchor = deep_anchor_owned.view();
    const int deep_px = count_nonzero(deep_anchor);
    std::vector<float> dist_to_deep;
    if (deep_px > 0) {
        dist_to_deep = compute_edt_l2(deep_anchor);
    }

    // A. 日间焦散青绿近岸水带 + 夜间低画质涉水槽测地补齐（紧贴深海 <=18px@320w，不污染夕阳暖海）：
    if (deep_px >= area_from_720(10000) && warm_ctx < 0.42 && cool_snow_r < 0.25 &&
        dist_to_deep.size() == static_cast<std::size_t>(kWorkW * kWorkH)) {
        double deep_med_v = 115.0;
        double deep_med_rb = 0.15;
        compute_mask_color_stats(small.view(), hsv.view(), deep_anchor, deep_med_v, deep_med_rb);
        const bool allow_night_trough = (warm_ctx < 0.12 && deep_med_v <= 142.0);
        {
            Image shelf(kWorkW, kWorkH, 1, 0);
            int shelf_cnt = 0;
            for (int y = 0; y < kWorkH; ++y) {
                const std::uint8_t* vr = valid.row(y);
                const std::uint8_t* br = small.row(y);
                const std::uint8_t* hr = hsv.row(y);
                const float* dr = dist_to_deep.data() + static_cast<std::size_t>(y * kWorkW);
                std::uint8_t* dst = shelf.row(y);
                for (int x = 0; x < kWorkW; ++x) {
                    if (vr[x] == 0 || dr[x] > 18.0f) continue;
                    const int b = br[x * 3 + 0];
                    const int g = br[x * 3 + 1];
                    const int r = br[x * 3 + 2];
                    const int h = hr[x * 3 + 0];
                    const int s = hr[x * 3 + 1];
                    const int v = hr[x * 3 + 2];
                    const double rb = static_cast<double>(r) / std::max(b, 1);
                    const double rg = static_cast<double>(r) / std::max(g, 1);
                    const int bg = b - g;
                    const bool pure_cyan_shelf =
                        (h >= 85 && h <= 99 && s >= 105 && v >= 56 && v <= 228 &&
                         rb <= 0.48 && rg <= 0.45 && bg >= -22);
                    const bool dark_trough =
                        allow_night_trough &&
                        (h >= 93 && h <= 114 && s >= 68 && v >= 52 && v <= 124 &&
                         bg >= 6 && bg <= 26 && rb <= 0.66 && rg <= 0.78 && (b - r) >= 22);
                    if (pure_cyan_shelf || dark_trough) {
                        dst[x] = 255;
                        ++shelf_cnt;
                    }
                }
            }
            if (shelf_cnt >= area_from_720(2500)) {
                shelf = morph_open_binary(shelf.view(), 3);
                Image merged = or_binary(out.ocean.mask_small.view(), shelf.view());
                merged = filter_components_custom(
                    merged.view(), [&](const ComponentStat&, const std::vector<int>& pts) {
                        for (int idx : pts) {
                            if (deep_anchor.row(idx / kWorkW)[idx % kWorkW] != 0) return true;
                        }
                        return false;
                    });
                const int merged_px = count_nonzero(merged.view());
                if (merged_px > count_nonzero(out.ocean.mask_small.view())) {
                    out.ocean.mask_small = std::move(merged);
                    out.ocean.ocean_area_720 = static_cast<int>(std::lround(merged_px * kAreaTo720));
                    out.ocean.ocean_ratio = static_cast<double>(merged_px) / static_cast<double>(total_valid);
                }
            }
        }
    }

    // B. 连通绿松石/海葵赶海浅滩独立识别。
    detect_connected_tidal_flat(small.view(), hsv.view(), valid.view(), grass_r, cool_snow_r,
                                /*allow_nav_merge=*/true, out);
}

// 统计 HUD 有效陆地区（非海面且非木码头）的绿草/雪地/沙滩比例，仅用于内陆防越界与宽沙滩区分，
// 严禁反向修改或覆盖 coastal_seg.onnx 产出的海面与木码头掩膜。
void populate_inland_surface_ratios(const ImageView& frame_bgr,
                                    const CoordMapper* mapper,
                                    CoastalSceneSegment& out) {
    out.inland_grass_ratio = 0.0;
    out.inland_snow_ratio = 0.0;
    out.beach_sand_ratio = 0.0;
    if (frame_bgr.empty() || frame_bgr.channels() < 3) {
        return;
    }

    const Image small = downsample_work(frame_bgr);
    if (small.empty()) {
        return;
    }
    const Image hsv = bgr_to_hsv(small.view());
    const Image gray = to_gray8(small.view());
    const Image hud_valid = build_hud_valid_mask_small(kWorkW, kWorkH, /*bazaar_layout=*/false, mapper);
    const bool has_ocean = (!out.ocean.mask_small.empty() &&
                            out.ocean.mask_small.width() == kWorkW &&
                            out.ocean.mask_small.height() == kWorkH);
    const bool has_pier = (!out.pier_mask_small.empty() &&
                           out.pier_mask_small.width() == kWorkW &&
                           out.pier_mask_small.height() == kWorkH);
    const bool has_tidal = (!out.tidal_mask_small.empty() &&
                            out.tidal_mask_small.width() == kWorkW &&
                            out.tidal_mask_small.height() == kWorkH);
    const bool has_beach_shoal = (!out.beach_shoal_mask_small.empty() &&
                                  out.beach_shoal_mask_small.width() == kWorkW &&
                                  out.beach_shoal_mask_small.height() == kWorkH);
    const bool night_star_grass = is_night_star_grass_inland(
        small.view(), hsv.view(), hud_valid.view(),
        has_ocean ? out.ocean.mask_small.view() : ImageView{},
        has_pier ? out.pier_mask_small.view() : ImageView{},
        out.raw_deep_ocean_ratio);

    // 沙滩统计带覆盖 y∈[18%, 86%]（避开顶栏与底边），兼顾面海背沙/掉头后干沙滩位于上半屏的构图。
    const int sand_y0 = kWorkH * 18 / 100;
    const int sand_y1 = kWorkH * 86 / 100;
    int land_total = 0;
    int grass_cnt = 0;
    int snow_cnt = 0;
    int sand_band_total = 0;
    int sand_cnt = 0;

    for (int y = 0; y < kWorkH; ++y) {
        const std::uint8_t* vr = hud_valid.row(y);
        const std::uint8_t* br = small.row(y);
        const std::uint8_t* hr = hsv.row(y);
        const std::uint8_t* gr_cur = gray.row(y);
        const std::uint8_t* gr_up = (y > 0) ? gray.row(y - 1) : gr_cur;
        const std::uint8_t* gr_dn = (y + 1 < kWorkH) ? gray.row(y + 1) : gr_cur;
        const std::uint8_t* orow = has_ocean ? out.ocean.mask_small.row(y) : nullptr;
        const std::uint8_t* prow = has_pier ? out.pier_mask_small.row(y) : nullptr;
        const std::uint8_t* trow = (has_tidal && !night_star_grass) ? out.tidal_mask_small.row(y) : nullptr;
        const std::uint8_t* srow = (has_beach_shoal && !night_star_grass) ? out.beach_shoal_mask_small.row(y) : nullptr;
        const bool in_sand_band = (y >= sand_y0 && y < sand_y1);
        for (int x = 0; x < kWorkW; ++x) {
            if (vr[x] == 0) continue;
            if (orow != nullptr && orow[x] != 0) continue;
            if (prow != nullptr && prow[x] != 0) continue;
            if (trow != nullptr && trow[x] != 0) continue;
            if (srow != nullptr && srow[x] != 0) continue;

            ++land_total;
            const int b = br[x * 3 + 0];
            const int g = br[x * 3 + 1];
            const int r = br[x * 3 + 2];
            const int h = hr[x * 3 + 0];
            const int s = hr[x * 3 + 1];
            const int v = hr[x * 3 + 2];

            // 剔除偏青偏蓝浅滩水色（H>=72 且 B>=R+14），避免潮间带青绿浅水被误计入内陆绿草；
            // 若已确认夜间青绿星草内陆（无深海+大片青绿草+地面暖黄星斑），将该青绿草地如实计入 inland_grass_ratio。
            const bool is_cool_shallow = (h >= 72 && b >= r + 14);
            const bool is_night_teal_turf =
                (h >= 70 && h <= 98 && s >= 75 && v >= 45 && v <= 150 && (g - r) >= 16 && (b - r) >= 16);
            const bool is_grass =
                (night_star_grass && is_night_teal_turf) ||
                (!is_cool_shallow && h >= 34 && h <= 82 && s >= 65 && v >= 45 && g >= r + 8 && g >= b + 10);
            // 仅将真实高亮冷白雪地计入 inland_snow_ratio，排除拂晓/月光淡紫灰平沙滩（实测 V∈[165,188], S≈20..33）。
            const bool is_snow =
                (v >= 198 && s <= 35 && r >= 175 && g >= 180 && b >= 190 &&
                 b >= r - 8 && b >= g - 8);
            if (is_grass) {
                ++grass_cnt;
            } else if (is_snow) {
                ++snow_cnt;
            }
            if (in_sand_band) {
                ++sand_band_total;
                if (!is_grass && !is_snow) {
                    // 1) 白天与黄昏暖暗沙滩：要求真实黄棕暖色 (G>=B+3, H∈[3,34])，严格排除洋红/暮色石砖 (G≈B, H=0)。
                    const bool is_warm_sand =
                        (r >= 78 && g >= 52 && b >= 36 &&
                         r >= g - 10 && g >= b + 3 &&
                         (r - b) >= 8 && (r - b) <= 95 &&
                         h >= 3 && h <= 34 && s <= 178);
                    // 2) 夜间与拂晓/月光低纹理冷蓝灰/冷紫灰干湿沙滩：要求局部梯度平滑且 B>R/B>G、低中饱和，
                    //    覆盖 V<=192 平滑冷紫灰平滩，同时与高亮冷白雪地（V>=198, G>=180）及高纹理石砖/岩壁严格隔离。
                    const int xl = std::max(0, x - 1);
                    const int xr = std::min(kWorkW - 1, x + 1);
                    const int gx = std::abs(static_cast<int>(gr_cur[xr]) - static_cast<int>(gr_cur[xl]));
                    const int gy = std::abs(static_cast<int>(gr_dn[x]) - static_cast<int>(gr_up[x]));
                    const bool smooth_px = (gx + gy <= 14);
                    const bool is_night_cool_sand =
                        smooth_px && !is_night_teal_turf &&
                        (r >= 52 && r <= 182 && g >= 54 && g <= 178 && b >= 66 && b <= 192 &&
                         (b - r) >= 4 && (b - r) <= 36 &&
                         (b - g) >= 3 && (b - g) <= 30 &&
                         std::abs(r - g) <= 18 &&
                         s >= 16 && s <= 95 && v >= 66 && v <= 192 &&
                         h >= 98 && h <= 155);
                    // 3) 晨昏低纹理玫瑰灰棕干湿沙滩（如 R15 t0804s 实测 R=121..147, G=108..140, B=107..142, S≈12..36）：
                    //    严格受 smooth_px (gx+gy<=14) 与 !is_night_teal_turf 门控，要求轻微偏暖/玫瑰红 (R>=G+1, R>=B+2)
                    //    且 |G-B|<=8、R-B<=28、S∈[5,52]、V∈[74,188]，填平 is_warm_sand (G>=B+3) 与 is_night_cool_sand
                    //    (B-R>=4) 之间的色度夹缝，同时隔离中性灰平石 (R<=B, S<5)、暮色洋红石砖 (S≈70, R-B=32)、
                    //    高纹理岩壁/村庄石砖 (gx+gy>14) 与高亮冷白雪 (V>=198)。
                    const bool is_dusk_neutral_sand =
                        smooth_px && !is_night_teal_turf &&
                        (r >= 74 && r <= 188 && g >= 60 && g <= 184 && b >= 60 && b <= 184 &&
                         r >= g + 1 && r >= b + 2 &&
                         std::abs(g - b) <= 8 &&
                         (r - b) <= 28 &&
                         s >= 5 && s <= 52 &&
                         v >= 74 && v <= 188);
                    if (is_warm_sand || is_night_cool_sand || is_dusk_neutral_sand) {
                        ++sand_cnt;
                    }
                }
            }
        }
    }

    const int total_valid = std::max(1, count_nonzero(hud_valid.view()));
    if (land_total >= 60) {
        // 当角色站在满屏宽浅滩上（on_tidal_flat && tidal_ratio >= 0.50）且扣除水域后仅剩不足 25% 的极小边角碎片时，
        // 为分母设置 total_valid/4 下限，避免 2%~4% 的远景边角草点被极小分母放大为 >0.50 的伪内陆草地占比。
        const int denom = (out.on_tidal_flat && out.tidal_ratio >= 0.50)
                              ? std::max(land_total, total_valid / 4)
                              : land_total;
        out.inland_grass_ratio = static_cast<double>(grass_cnt) / static_cast<double>(denom);
        out.inland_snow_ratio = static_cast<double>(snow_cnt) / static_cast<double>(denom);
    }
    if (sand_band_total >= 40) {
        out.beach_sand_ratio = static_cast<double>(sand_cnt) / static_cast<double>(sand_band_total);
    }
}

// O(W*H) 可分离矩形膨胀（radius=12 等价 25x25 核），供浅滩拓扑桥接使用，避免移动端 625 次/像素暴力卷积。
Image dilate_box_fast(const ImageView& mask, int radius) {
    if (mask.empty() || mask.channels() != 1 || radius <= 0) {
        return Image::from_view(mask);
    }
    const int w = mask.width();
    const int h = mask.height();
    Image tmp(w, h, 1, 0);
    std::vector<int> prefix(static_cast<std::size_t>(std::max(w, h) + 1), 0);
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* src = mask.row(y);
        std::uint8_t* dst = tmp.row(y);
        prefix[0] = 0;
        for (int x = 0; x < w; ++x) {
            prefix[static_cast<std::size_t>(x + 1)] = prefix[static_cast<std::size_t>(x)] + (src[x] != 0 ? 1 : 0);
        }
        for (int x = 0; x < w; ++x) {
            const int l = std::max(0, x - radius);
            const int r = std::min(w, x + radius + 1);
            dst[x] = (prefix[static_cast<std::size_t>(r)] - prefix[static_cast<std::size_t>(l)] > 0) ? 255 : 0;
        }
    }
    Image out(w, h, 1, 0);
    for (int x = 0; x < w; ++x) {
        prefix[0] = 0;
        for (int y = 0; y < h; ++y) {
            prefix[static_cast<std::size_t>(y + 1)] = prefix[static_cast<std::size_t>(y)] + (tmp.row(y)[x] != 0 ? 1 : 0);
        }
        for (int y = 0; y < h; ++y) {
            const int t = std::max(0, y - radius);
            const int b = std::min(h, y + radius + 1);
            out.row(y)[x] = (prefix[static_cast<std::size_t>(b)] - prefix[static_cast<std::size_t>(t)] > 0) ? 255 : 0;
        }
    }
    return out;
}

bool is_beach_true_green_grass_pixel(int b, int g, int r, int h, int s, int v, bool night_star_grass) noexcept {
    // 剔除偏青蓝浅水色，避免把真浅滩误伤为绿草；同时在夜星草内陆场景纳入夜青绿草地判定。
    const bool is_cool_shallow = (h >= 72 && b >= r + 14);
    const bool is_night_teal_turf =
        (h >= 70 && h <= 98 && s >= 75 && v >= 45 && v <= 150 && (g - r) >= 16 && (b - r) >= 16);
    if (night_star_grass && is_night_teal_turf) {
        return true;
    }
    return !is_cool_shallow && h >= 34 && h <= 82 && s >= 55 && v >= 42 && g >= r + 8 && g >= b + 10;
}

// 高饱和正翠绿草地像素（区分纯内陆草坪/草坡 H>=50,S>=135 与阳光黄绿海葵浅滩 H≈43..48,S≈115..132）。
bool is_beach_vivid_turf_grass_pixel(int b, int g, int r, int h, int s, int v) noexcept {
    const bool is_cool_shallow = (h >= 72 && b >= r + 14);
    return !is_cool_shallow && h >= 50 && h <= 82 && s >= 135 && v >= 42 && g >= r + 14 && g >= b + 16;
}

// 宽阳光海葵浅滩确认后，对 tidal_mask_small 边界紧邻的黄绿海藻水体做有界 8-连通补齐：
// 吸收远景边缘未被 beach_seg 覆盖的同源阳光海葵泛黄像素（防止推高 inland_grass_ratio），
// 同时以暖干沙（g < r+8 || g < b+10）与高饱和正翠绿草（is_beach_vivid_turf_grass_pixel）为硬断路，绝不跨沙蔓延至真草坪。
void expand_sunlit_seaweed_halo_in_tidal(const ImageView& small_180,
                                         const ImageView& hsv_180,
                                         const ImageView& hud_valid_180,
                                         const ImageView& deep_safe_180,
                                         const ImageView& pier_180,
                                         Image& tidal_180,
                                         int max_steps) {
    if (small_180.empty() || hsv_180.empty() || hud_valid_180.empty() || tidal_180.empty() || max_steps <= 0) {
        return;
    }
    const bool has_deep = (!deep_safe_180.empty() && deep_safe_180.width() == kWorkW && deep_safe_180.height() == kWorkH);
    const bool has_pier = (!pier_180.empty() && pier_180.width() == kWorkW && pier_180.height() == kWorkH);
    std::vector<int> dist(static_cast<std::size_t>(kWorkW * kWorkH), -1);
    std::vector<int> q;
    q.reserve(static_cast<std::size_t>(kWorkW * kWorkH / 4));
    for (int y = 0; y < kWorkH; ++y) {
        const std::uint8_t* tr = tidal_180.row(y);
        for (int x = 0; x < kWorkW; ++x) {
            if (tr[x] != 0) {
                const int idx = y * kWorkW + x;
                dist[static_cast<std::size_t>(idx)] = 0;
                q.push_back(idx);
            }
        }
    }
    for (std::size_t head = 0; head < q.size(); ++head) {
        const int idx = q[head];
        const int d = dist[static_cast<std::size_t>(idx)];
        if (d >= max_steps) continue;
        const int cx = idx % kWorkW;
        const int cy = idx / kWorkW;
        for (int dy = -1; dy <= 1; ++dy) {
            const int ny = cy + dy;
            if (ny < 0 || ny >= kWorkH) continue;
            const std::uint8_t* vr = hud_valid_180.row(ny);
            const std::uint8_t* br = small_180.row(ny);
            const std::uint8_t* hr = hsv_180.row(ny);
            const std::uint8_t* dr = has_deep ? deep_safe_180.row(ny) : nullptr;
            const std::uint8_t* pr = has_pier ? pier_180.row(ny) : nullptr;
            for (int dx = -1; dx <= 1; ++dx) {
                if (dx == 0 && dy == 0) continue;
                const int nx = cx + dx;
                if (nx < 0 || nx >= kWorkW) continue;
                const int nidx = ny * kWorkW + nx;
                if (dist[static_cast<std::size_t>(nidx)] >= 0) continue;
                if (vr[nx] == 0) continue;
                if (dr != nullptr && dr[nx] != 0) continue;
                if (pr != nullptr && pr[nx] != 0) continue;
                const int nb = br[nx * 3 + 0];
                const int ng = br[nx * 3 + 1];
                const int nr = br[nx * 3 + 2];
                const int nh = hr[nx * 3 + 0];
                const int ns = hr[nx * 3 + 1];
                const int nv = hr[nx * 3 + 2];
                if (is_beach_vivid_turf_grass_pixel(nb, ng, nr, nh, ns, nv)) continue;
                const bool is_sunlit_seaweed =
                    (nh >= 34 && nh <= 72 && ns >= 55 && ns <= 155 && nv >= 62 &&
                     ng >= nr + 8 && ng >= nb + 10);
                if (!is_sunlit_seaweed) continue;
                dist[static_cast<std::size_t>(nidx)] = d + 1;
                q.push_back(nidx);
            }
        }
    }
    for (int y = 0; y < kWorkH; ++y) {
        std::uint8_t* tr = tidal_180.row(y);
        for (int x = 0; x < kWorkW; ++x) {
            if (dist[static_cast<std::size_t>(y * kWorkW + x)] > 0) {
                tr[x] = 255;
            }
        }
    }
}

void fuse_beach_seg_into_coastal_scene(const ImageView& frame_bgr,
                                       const BeachSegResult& beach_res,
                                       const CoordMapper* mapper,
                                       CoastalSceneSegment& out) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3 ||
        beach_res.class_mask.empty() || beach_res.class_mask.channels() != 1) {
        return;
    }

    constexpr int kBeachW = BeachSegmenterAI::kInputW;
    constexpr int kBeachH = BeachSegmenterAI::kInputH;

    Image beach_cls = (beach_res.class_mask.width() == kBeachW && beach_res.class_mask.height() == kBeachH)
                          ? beach_res.class_mask.clone()
                          : resize(beach_res.class_mask.view(), kBeachW, kBeachH, InterpMode::Nearest);
    const Image bgr24 = to_bgr24(frame_bgr);
    if (bgr24.empty()) {
        return;
    }
    const Image bgr_b = (bgr24.width() == kBeachW && bgr24.height() == kBeachH)
                            ? bgr24
                            : resize(bgr24.view(), kBeachW, kBeachH, InterpMode::Area);
    if (bgr_b.empty()) {
        return;
    }
    const Image hsv_b = bgr_to_hsv(bgr_b.view());
    const Image hud_valid_b = build_hud_valid_mask_small(kBeachW, kBeachH, /*bazaar_layout=*/false, mapper);
    const Image hud_valid_180 = build_hud_valid_mask_small(kWorkW, kWorkH, /*bazaar_layout=*/false, mapper);
    const int total_valid_180 = std::max(1, count_nonzero(hud_valid_180.view()));

    const Image pier_b = (!out.pier_mask_small.empty() && out.pier_mask_small.channels() == 1)
                             ? resize(out.pier_mask_small.view(), kBeachW, kBeachH, InterpMode::Nearest)
                             : Image(kBeachW, kBeachH, 1, 0);
    const Image coastal_ocean_b = (!out.raw_deep_mask_small.empty() && out.raw_deep_mask_small.channels() == 1)
                                      ? resize(out.raw_deep_mask_small.view(), kBeachW, kBeachH, InterpMode::Nearest)
                                      : Image(kBeachW, kBeachH, 1, 0);
    // 已由连通青绿/海葵浅滩检测器确认为水域的像素，在 Step 2a 保护为浅滩；
    // 同时下方结合 beach_seg 自身宽海葵浅滩门控打破对旧 CV turq_ratio >= 0.08 的循环依赖。
    const Image tidal_b = (!out.tidal_mask_small.empty() && out.tidal_mask_small.channels() == 1)
                              ? resize(out.tidal_mask_small.view(), kBeachW, kBeachH, InterpMode::Nearest)
                              : Image(kBeachW, kBeachH, 1, 0);

    const Image small_180 = downsample_work(frame_bgr);
    const Image hsv_180 = small_180.empty() ? Image{} : bgr_to_hsv(small_180.view());
    bool night_star_grass = false;
    if (!small_180.empty() && !hsv_180.empty()) {
        night_star_grass = is_night_star_grass_inland(
            small_180.view(), hsv_180.view(), hud_valid_180.view(),
            out.raw_deep_mask_small.view(), out.pier_mask_small.view(), out.raw_deep_ocean_ratio);
    }

    // Step 1：木码头硬擦除 + HUD/左右底摇杆盲区擦除（beach_seg 无木码头类别，必须由 coastal_seg 裁决）。
    int valid_b_px = 0;
    int raw_shoal_b_px = 0;
    int raw_other_b_px = 0;
    int raw_shoal_vivid_grass_px = 0;
    for (int y = 0; y < kBeachH; ++y) {
        const std::uint8_t* vr = hud_valid_b.row(y);
        const std::uint8_t* pr = pier_b.row(y);
        const std::uint8_t* br = bgr_b.row(y);
        const std::uint8_t* hr = hsv_b.row(y);
        std::uint8_t* cr = beach_cls.row(y);
        for (int x = 0; x < kBeachW; ++x) {
            if (vr[x] == 0 || pr[x] != 0) {
                cr[x] = kBeachSegOther;
                continue;
            }
            ++valid_b_px;
            if (cr[x] == kBeachSegOther) {
                ++raw_other_b_px;
            } else if (cr[x] == kBeachSegShallowShoal) {
                ++raw_shoal_b_px;
                const int b = br[x * 3 + 0];
                const int g = br[x * 3 + 1];
                const int r = br[x * 3 + 2];
                const int h = hr[x * 3 + 0];
                const int s = hr[x * 3 + 1];
                const int v = hr[x * 3 + 2];
                if (is_beach_vivid_turf_grass_pixel(b, g, r, h, s, v)) {
                    ++raw_shoal_vivid_grass_px;
                }
            }
        }
    }
    const double raw_shoal_ratio =
        (valid_b_px > 0) ? (static_cast<double>(raw_shoal_b_px) / static_cast<double>(valid_b_px)) : 0.0;
    const double raw_other_ratio =
        (valid_b_px > 0) ? (static_cast<double>(raw_other_b_px) / static_cast<double>(valid_b_px)) : 1.0;
    const double raw_shoal_vivid_grass_ratio =
        (raw_shoal_b_px > 0) ? (static_cast<double>(raw_shoal_vivid_grass_px) / static_cast<double>(raw_shoal_b_px))
                             : 1.0;
    // 宽阳光海葵浅滩自证（打破 R20 Leg 3 turq_ratio < 0.08 时对旧 CV tidal_b 的循环依赖）：
    // 真实满屏阳光海葵浅滩（如 t0263s 及左右移位帧）在有效区内 SHALLOW_SHOAL >= 42%、OTHER < 55%，
    // 且内部高饱和正翠绿草占比 <= 8%；而 t0606s 左侧草坡（shoal<=35%, vivid_grass>=12%）、纯绿草（vivid=100%）、
    // 夜星草内陆与干岩广场（OTHER>=70%）均严格不满足。
    const bool is_broad_sunlit_anemone_shoal =
        !night_star_grass &&
        raw_shoal_ratio >= 0.42 &&
        raw_other_ratio < 0.55 &&
        raw_shoal_vivid_grass_ratio <= 0.08;

    // Step 2a：320x192 逐像素屏蔽真绿草与夜星草上的 shallow_shoal / beach_sand（根治内陆草坡误报）。
    // 若像素属于已连通浅滩 tidal_b 或已自证的宽阳光海葵浅滩（且非夜星草内陆），对 shallow_shoal 仅剔除
    // 高饱和正翠绿真草（保护阳光黄绿海葵水体不被误擦），对 beach_sand 始终保持全量绿草硬擦除。
    for (int y = 0; y < kBeachH; ++y) {
        const std::uint8_t* vr = hud_valid_b.row(y);
        const std::uint8_t* br = bgr_b.row(y);
        const std::uint8_t* hr = hsv_b.row(y);
        const std::uint8_t* tr = tidal_b.row(y);
        std::uint8_t* cr = beach_cls.row(y);
        for (int x = 0; x < kBeachW; ++x) {
            if (vr[x] == 0) continue;
            if (cr[x] != kBeachSegShallowShoal && cr[x] != kBeachSegBeachSand) continue;
            const int b = br[x * 3 + 0];
            const int g = br[x * 3 + 1];
            const int r = br[x * 3 + 2];
            const int h = hr[x * 3 + 0];
            const int s = hr[x * 3 + 1];
            const int v = hr[x * 3 + 2];
            if (cr[x] == kBeachSegShallowShoal && !night_star_grass &&
                (tr[x] != 0 || is_broad_sunlit_anemone_shoal)) {
                if (is_beach_vivid_turf_grass_pixel(b, g, r, h, s, v)) {
                    cr[x] = kBeachSegOther;
                }
                continue;
            }
            if (is_beach_true_green_grass_pixel(b, g, r, h, s, v, night_star_grass)) {
                cr[x] = kBeachSegOther;
            }
        }
    }

    // Step 3：夕阳反光双模互证 — 保留 coastal_seg 中面积 >= 80 px 且满足：
    //   (a) mean(beach_seg == SEG_OTHER) < 0.25（如夕阳反光海面 beach_seg 判为 sand/shoal，强力拉回深海），或
    //   (b) mean(beach_seg == SEG_DEEP_OCEAN) >= 0.30 或 (deep_cnt >= 300 且占比 >= 10%)
    //       （远景海平面被 beach_seg 归入 OTHER/SHOAL 但已与深海连通确认）；
    // 暮色内陆草地假海面同时满足 OTHER >= 0.25 且 DEEP == 0，100% 被拒绝。
    Image coastal_ocean_masked(kBeachW, kBeachH, 1, 0);
    for (int y = 0; y < kBeachH; ++y) {
        const std::uint8_t* vr = hud_valid_b.row(y);
        const std::uint8_t* pr = pier_b.row(y);
        const std::uint8_t* orow = coastal_ocean_b.row(y);
        std::uint8_t* dst = coastal_ocean_masked.row(y);
        for (int x = 0; x < kBeachW; ++x) {
            if (vr[x] != 0 && pr[x] == 0 && orow[x] != 0) {
                dst[x] = 255;
            }
        }
    }
    const Image coastal_ocean_seg = filter_components_custom(
        coastal_ocean_masked.view(), [&](const ComponentStat& st, const std::vector<int>& pts) {
            if (st.area < 80) {
                return false;
            }
            int other_cnt = 0;
            int deep_cnt = 0;
            int shoal_cnt = 0;
            for (int idx : pts) {
                const std::uint8_t c = beach_cls.row(idx / kBeachW)[idx % kBeachW];
                if (c == kBeachSegOther) {
                    ++other_cnt;
                } else if (c == kBeachSegDeepOcean) {
                    ++deep_cnt;
                } else if (c == kBeachSegShallowShoal) {
                    ++shoal_cnt;
                }
            }
            const bool low_other = (static_cast<double>(other_cnt) < 0.25 * static_cast<double>(st.area));
            const bool confirmed_deep =
                (static_cast<double>(deep_cnt) >= 0.30 * static_cast<double>(st.area)) ||
                (deep_cnt >= 300 &&
                 static_cast<double>(deep_cnt) >= 0.10 * static_cast<double>(st.area) &&
                 static_cast<double>(deep_cnt + shoal_cnt) >= 0.30 * static_cast<double>(st.area));
            return low_other || confirmed_deep;
        });

    Image deep_safe_b(kBeachW, kBeachH, 1, 0);
    for (int y = 0; y < kBeachH; ++y) {
        const std::uint8_t* vr = hud_valid_b.row(y);
        const std::uint8_t* pr = pier_b.row(y);
        const std::uint8_t* cor = coastal_ocean_seg.row(y);
        std::uint8_t* cr = beach_cls.row(y);
        std::uint8_t* dr = deep_safe_b.row(y);
        for (int x = 0; x < kBeachW; ++x) {
            if (vr[x] == 0 || pr[x] != 0) continue;
            if (cor[x] != 0) {
                dr[x] = 255;
                // 从 sand/shoal 擦除被 coastal_ocean_seg 拉回的夕阳反光深海像素。
                if (cr[x] == kBeachSegBeachSand || cr[x] == kBeachSegShallowShoal) {
                    cr[x] = kBeachSegDeepOcean;
                }
            } else if (cr[x] == kBeachSegDeepOcean) {
                dr[x] = 255;
            }
        }
    }

    // Step 2b：浅滩拓扑筛选 — 有深海锚点(>=180 px)时要求与 deep 的 25x25 膨胀桥接区相交；
    // 无深海锚点(<180 px)时打破对融合前旧 CV inland_grass_ratio 的循环依赖，直接校验：
    //   SEG_OTHER < 0.70、!night_star_grass，且扣除 shoal/deep 后的残余真绿草占比达标。
    const int deep_px = count_nonzero(deep_safe_b.view());
    Image shoal_raw_b(kBeachW, kBeachH, 1, 0);
    for (int y = 0; y < kBeachH; ++y) {
        const std::uint8_t* cr = beach_cls.row(y);
        std::uint8_t* sr = shoal_raw_b.row(y);
        for (int x = 0; x < kBeachW; ++x) {
            if (cr[x] == kBeachSegShallowShoal) {
                sr[x] = 255;
            }
        }
    }
    Image shoal_cand_b = morph_open_binary(shoal_raw_b.view(), 5);
    Image shoal_safe_b(kBeachW, kBeachH, 1, 0);
    if (deep_px >= 180) {
        const Image deep_bridge = dilate_box_fast(deep_safe_b.view(), 12); // 2*12+1 = 25x25
        shoal_safe_b = filter_components_custom(
            shoal_cand_b.view(), [&](const ComponentStat&, const std::vector<int>& pts) {
                for (int idx : pts) {
                    if (deep_bridge.row(idx / kBeachW)[idx % kBeachW] != 0) {
                        return true;
                    }
                }
                return false;
            });
    } else {
        int valid_px = 0;
        int other_px = 0;
        int rem_land_px = 0;
        int rem_grass_px = 0;
        int cand_shoal_px = 0;
        for (int y = 0; y < kBeachH; ++y) {
            const std::uint8_t* vr = hud_valid_b.row(y);
            const std::uint8_t* cr = beach_cls.row(y);
            const std::uint8_t* dr = deep_safe_b.row(y);
            const std::uint8_t* sr = shoal_cand_b.row(y);
            const std::uint8_t* pr = pier_b.row(y);
            const std::uint8_t* br = bgr_b.row(y);
            const std::uint8_t* hr = hsv_b.row(y);
            for (int x = 0; x < kBeachW; ++x) {
                if (vr[x] == 0) continue;
                ++valid_px;
                if (cr[x] == kBeachSegOther) {
                    ++other_px;
                }
                if (sr[x] != 0) {
                    ++cand_shoal_px;
                    continue;
                }
                if (dr[x] != 0 || pr[x] != 0) continue;
                ++rem_land_px;
                const int b = br[x * 3 + 0];
                const int g = br[x * 3 + 1];
                const int r = br[x * 3 + 2];
                const int h = hr[x * 3 + 0];
                const int s = hr[x * 3 + 1];
                const int v = hr[x * 3 + 2];
                if (is_beach_true_green_grass_pixel(b, g, r, h, s, v, night_star_grass)) {
                    ++rem_grass_px;
                }
            }
        }
        const double other_valid_ratio =
            (valid_px > 0) ? (static_cast<double>(other_px) / static_cast<double>(valid_px)) : 1.0;
        const double rem_grass_valid_ratio =
            (valid_px > 0) ? (static_cast<double>(rem_grass_px) / static_cast<double>(valid_px)) : 1.0;
        const double rem_grass_land_ratio =
            (rem_land_px > 0) ? (static_cast<double>(rem_grass_px) / static_cast<double>(rem_land_px)) : 0.0;
        const bool residual_grass_ok = is_broad_sunlit_anemone_shoal
                                           ? (rem_grass_valid_ratio < 0.38)
                                           : (rem_grass_land_ratio < 0.24);
        if (!night_star_grass && cand_shoal_px >= 120 && other_valid_ratio < 0.70 && residual_grass_ok) {
            shoal_safe_b = std::move(shoal_cand_b);
        }
    }

    // Step 4：净化后的沙滩种子执行 heal_beach_seg_mask；
    // 严格遵守导航安全铁律：out.ocean.mask_small 与 out.raw_deep_mask_small 仅保持 deep_safe_180（不可涉水深海墙），
    // 严禁将可涉水浅滩 shoal_safe_180 并入 out.ocean.mask_small；shoal_safe_180 写入 beach_shoal_mask_small 并 OR 进 tidal_mask_small。
    Image sand_seed_b(kBeachW, kBeachH, 1, 0);
    Image heal_excl_b(kBeachW, kBeachH, 1, 0);
    for (int y = 0; y < kBeachH; ++y) {
        const std::uint8_t* cr = beach_cls.row(y);
        const std::uint8_t* pr = pier_b.row(y);
        const std::uint8_t* dr = deep_safe_b.row(y);
        const std::uint8_t* sr = shoal_safe_b.row(y);
        std::uint8_t* sandr = sand_seed_b.row(y);
        std::uint8_t* exclr = heal_excl_b.row(y);
        for (int x = 0; x < kBeachW; ++x) {
            if (pr[x] != 0 || dr[x] != 0 || sr[x] != 0) {
                exclr[x] = 255;
            } else if (cr[x] == kBeachSegBeachSand) {
                sandr[x] = 255;
            }
        }
    }
    const Image sand_healed_b = heal_beach_seg_mask(
        bgr_b.view(), sand_seed_b.view(), hud_valid_b.view(), heal_excl_b.view(), night_star_grass);

    Image deep_safe_180 = resize(deep_safe_b.view(), kWorkW, kWorkH, InterpMode::Nearest);
    Image shoal_safe_180 = resize(shoal_safe_b.view(), kWorkW, kWorkH, InterpMode::Nearest);
    Image sand_healed_180 = resize(sand_healed_b.view(), kWorkW, kWorkH, InterpMode::Nearest);
    for (int y = 0; y < kWorkH; ++y) {
        const std::uint8_t* vr = hud_valid_180.row(y);
        const std::uint8_t* prow = (!out.pier_mask_small.empty() && out.pier_mask_small.width() == kWorkW &&
                                    out.pier_mask_small.height() == kWorkH)
                                       ? out.pier_mask_small.row(y)
                                       : nullptr;
        std::uint8_t* dr = deep_safe_180.row(y);
        std::uint8_t* sr = shoal_safe_180.row(y);
        std::uint8_t* sandr = sand_healed_180.row(y);
        for (int x = 0; x < kWorkW; ++x) {
            if (vr[x] == 0 || (prow != nullptr && prow[x] != 0)) {
                dr[x] = 0;
                sr[x] = 0;
                sandr[x] = 0;
                continue;
            }
            if (dr[x] != 0) {
                sr[x] = 0;
                sandr[x] = 0;
            } else if (sr[x] != 0) {
                sandr[x] = 0;
            }
        }
    }

    const int deep_180_px = count_nonzero(deep_safe_180.view());
    const int shoal_180_px = count_nonzero(shoal_safe_180.view());
    out.raw_deep_mask_small = deep_safe_180.clone();
    out.raw_deep_ocean_ratio = static_cast<double>(deep_180_px) / static_cast<double>(total_valid_180);

    // 导航深海墙严格只含 deep_safe_180，零污染 feet_water_ratio / ahead_water_ratio。
    out.ocean.mask_small = deep_safe_180.clone();
    out.ocean.pre_tidal_mask_small = deep_safe_180.clone();
    out.ocean.pre_tidal_ocean_ratio = out.raw_deep_ocean_ratio;
    out.ocean.ocean_area_720 = static_cast<int>(std::lround(deep_180_px * kAreaTo720));
    out.ocean.strict_area_720 = out.ocean.ocean_area_720;
    out.ocean.ocean_ratio = out.raw_deep_ocean_ratio;
    out.ocean.mode = (out.ocean.ocean_area_720 >= 8000) ? OceanLightingMode::DeepOcean : OceanLightingMode::None;

    if (shoal_180_px >= 40) {
        out.ocean.used_tidal_branch = true;
        out.tidal_mask_small = out.tidal_mask_small.empty()
                                   ? shoal_safe_180.clone()
                                   : or_binary(out.tidal_mask_small.view(), shoal_safe_180.view());
        // 扣除深海与木码头像素，防止 ocean_ratio 与 tidal_ratio 重叠双计。
        for (int y = 0; y < kWorkH; ++y) {
            const std::uint8_t* vr = hud_valid_180.row(y);
            const std::uint8_t* dr = deep_safe_180.row(y);
            const std::uint8_t* prow = (!out.pier_mask_small.empty() && out.pier_mask_small.width() == kWorkW &&
                                        out.pier_mask_small.height() == kWorkH)
                                           ? out.pier_mask_small.row(y)
                                           : nullptr;
            std::uint8_t* tr = out.tidal_mask_small.row(y);
            for (int x = 0; x < kWorkW; ++x) {
                if (vr[x] == 0 || dr[x] != 0 || (prow != nullptr && prow[x] != 0)) {
                    tr[x] = 0;
                }
            }
        }
        // 宽阳光海葵浅滩（如 t0263s 及左右移位帧）启用有界阳光海藻光晕补齐，吸收紧邻边缘的泛黄海葵水体，
        // 压低伪 inland_grass_ratio（暖干沙与正翠绿草硬断路，绝不越沙蔓延至草坪）。
        if (is_broad_sunlit_anemone_shoal && !night_star_grass &&
            shoal_180_px >= area_from_720(6000) && !small_180.empty() && !hsv_180.empty()) {
            expand_sunlit_seaweed_halo_in_tidal(small_180.view(), hsv_180.view(), hud_valid_180.view(),
                                                deep_safe_180.view(), out.pier_mask_small.view(),
                                                out.tidal_mask_small, /*max_steps=*/40);
        }

        const int tidal_px = count_nonzero(out.tidal_mask_small.view());
        const double full_tidal_ratio = static_cast<double>(tidal_px) / static_cast<double>(total_valid_180);
        const int fx0 = std::clamp(static_cast<int>(std::lround(kWorkW * 0.36)), 0, kWorkW - 1);
        const int fx1 = std::clamp(static_cast<int>(std::lround(kWorkW * 0.64)), fx0 + 1, kWorkW);
        const int fy0 = std::clamp(static_cast<int>(std::lround(kWorkH * 0.44)), 0, kWorkH - 1);
        const int fy1 = std::clamp(static_cast<int>(std::lround(kWorkH * 0.76)), fy0 + 1, kWorkH);
        int feet_valid = 0;
        int feet_tidal = 0;
        for (int y = fy0; y < fy1; ++y) {
            const std::uint8_t* vr = hud_valid_180.row(y);
            const std::uint8_t* tr = out.tidal_mask_small.row(y);
            for (int x = fx0; x < fx1; ++x) {
                if (vr[x] == 0) continue;
                ++feet_valid;
                if (tr[x] != 0) ++feet_tidal;
            }
        }
        const double feet_tidal_ratio =
            (feet_valid > 0) ? (static_cast<double>(feet_tidal) / static_cast<double>(feet_valid)) : 0.0;
        const bool on_flat =
            (feet_tidal_ratio >= 0.15) || (full_tidal_ratio >= 0.20 && feet_tidal_ratio >= 0.06);
        if (on_flat || full_tidal_ratio >= 0.08) {
            out.tidal_ratio = std::max(out.tidal_ratio, full_tidal_ratio);
            out.on_tidal_flat = out.on_tidal_flat || on_flat;
            if (out.raw_deep_ocean_ratio < 0.015) {
                out.used_tidal_fallback = true;
            }
        }
    }

    out.beach_sand_mask_small = std::move(sand_healed_180);
    out.beach_shoal_mask_small = std::move(shoal_safe_180);
    out.used_beach_seg_onnx = true;

    // 重算内陆草地/雪地占比（扣除深海、木码头与浅滩），并用净化修复后的真实沙滩占比接管 beach_sand_ratio。
    populate_inland_surface_ratios(frame_bgr, mapper, out);
    const int sand_y0 = kWorkH * 18 / 100;
    const int sand_y1 = kWorkH * 86 / 100;
    int band_land_total = 0;
    int band_sand_cnt = 0;
    int all_land_total = 0;
    int all_sand_cnt = 0;
    const bool has_tidal_final = (!out.tidal_mask_small.empty() && out.tidal_mask_small.width() == kWorkW &&
                                  out.tidal_mask_small.height() == kWorkH);
    const bool has_shoal_final = (!out.beach_shoal_mask_small.empty() && out.beach_shoal_mask_small.width() == kWorkW &&
                                  out.beach_shoal_mask_small.height() == kWorkH);
    for (int y = 0; y < kWorkH; ++y) {
        const std::uint8_t* vr = hud_valid_180.row(y);
        const std::uint8_t* orow = out.ocean.mask_small.row(y);
        const std::uint8_t* prow = (!out.pier_mask_small.empty() && out.pier_mask_small.width() == kWorkW &&
                                    out.pier_mask_small.height() == kWorkH)
                                       ? out.pier_mask_small.row(y)
                                       : nullptr;
        const std::uint8_t* trow = has_tidal_final ? out.tidal_mask_small.row(y) : nullptr;
        const std::uint8_t* shrow = has_shoal_final ? out.beach_shoal_mask_small.row(y) : nullptr;
        const std::uint8_t* srow = out.beach_sand_mask_small.row(y);
        const bool in_band = (y >= sand_y0 && y < sand_y1);
        for (int x = 0; x < kWorkW; ++x) {
            if (vr[x] == 0 || orow[x] != 0 || (prow != nullptr && prow[x] != 0) ||
                (trow != nullptr && trow[x] != 0) || (shrow != nullptr && shrow[x] != 0)) {
                continue;
            }
            ++all_land_total;
            if (srow[x] != 0) ++all_sand_cnt;
            if (in_band) {
                ++band_land_total;
                if (srow[x] != 0) ++band_sand_cnt;
            }
        }
    }
    if (band_land_total >= 40) {
        out.beach_sand_ratio = static_cast<double>(band_sand_cnt) / static_cast<double>(band_land_total);
    } else if (all_land_total >= 40) {
        out.beach_sand_ratio = static_cast<double>(all_sand_cnt) / static_cast<double>(all_land_total);
    } else {
        out.beach_sand_ratio = 0.0;
    }
}

bool should_trigger_beach_seg_synergy(const ImageView& frame_bgr,
                                      const CoastalSceneSegment& base_scene,
                                      const BeachSegmenterAI* beach_seg,
                                      bool force_beach_seg) {
    if (beach_seg == nullptr || !beach_seg->ready()) {
        return false;
    }
    if (force_beach_seg) {
        return true;
    }
    // 帧率保护快路：非赶海模式且本帧已有明确深海时 0 额外开销跳过 beach_seg。
    if (base_scene.raw_deep_ocean_ratio >= 0.14 && base_scene.ocean.ocean_ratio >= 0.22) {
        return false;
    }
    // 纯地图遮罩或高纯度内陆雪地跳过 beach_seg，避免内陆场景白耗 CPU。
    if (is_map_overlay_frame(frame_bgr)) {
        return false;
    }
    if (base_scene.raw_deep_ocean_ratio < 0.01 && base_scene.tidal_ratio < 0.05) {
        if (base_scene.inland_snow_ratio >= 0.45) {
            return false;
        }
        // 打破 R20 Leg 3 (turq_ratio < 0.08 阳光黄绿海葵浅滩) 的循环跳过：
        // 仅当低海面帧确认为高纯度内陆纯绿草（高饱和正翠绿主导且无暖橙海葵/青蓝浅水痕迹）或夜星草内陆时才跳过；
        // 偏黄绿且含暖橙海葵点或浅水痕迹的低海面帧必须放行 beach_seg 出图救回浅滩。
        if (base_scene.inland_grass_ratio >= 0.45) {
            const Image small = downsample_work(frame_bgr);
            if (!small.empty()) {
                const Image hsv = bgr_to_hsv(small.view());
                const Image hud_valid = build_hud_valid_mask_small(kWorkW, kWorkH, /*bazaar_layout=*/false, nullptr);
                if (is_night_star_grass_inland(small.view(), hsv.view(), hud_valid.view(),
                                               base_scene.raw_deep_mask_small.view(),
                                               base_scene.pier_mask_small.view(),
                                               base_scene.raw_deep_ocean_ratio)) {
                    return false;
                }
                int valid_px = 0;
                int vivid_grass_px = 0;
                int warm_anemone_px = 0;
                int cyan_trace_px = 0;
                for (int y = 0; y < kWorkH; ++y) {
                    const std::uint8_t* vr = hud_valid.row(y);
                    const std::uint8_t* br = small.row(y);
                    const std::uint8_t* hr = hsv.row(y);
                    for (int x = 0; x < kWorkW; ++x) {
                        if (vr[x] == 0) continue;
                        ++valid_px;
                        const int b = br[x * 3 + 0];
                        const int g = br[x * 3 + 1];
                        const int r = br[x * 3 + 2];
                        const int h = hr[x * 3 + 0];
                        const int s = hr[x * 3 + 1];
                        const int v = hr[x * 3 + 2];
                        if (is_beach_vivid_turf_grass_pixel(b, g, r, h, s, v)) {
                            ++vivid_grass_px;
                        } else if (h <= 26 && s >= 70 && v >= 70 && r >= g + 14 && r >= b + 28) {
                            ++warm_anemone_px;
                        } else if (h >= 70 && h <= 115 && s >= 45 && v >= 60 && b >= r + 6) {
                            ++cyan_trace_px;
                        }
                    }
                }
                if (valid_px > 0) {
                    const double vivid_r = static_cast<double>(vivid_grass_px) / static_cast<double>(valid_px);
                    const double anem_r = static_cast<double>(warm_anemone_px) / static_cast<double>(valid_px);
                    const double cyan_r = static_cast<double>(cyan_trace_px) / static_cast<double>(valid_px);
                    if (vivid_r >= 0.45 && anem_r < 0.015 && cyan_r < 0.015) {
                        return false;
                    }
                }
            }
        }
    }
    return true;
}

} // namespace

Image heal_beach_seg_mask(const ImageView& bgr_320x192,
                          const ImageView& sand_seed_320x192,
                          const ImageView& valid_mask_320x192,
                          const ImageView& exclude_mask_320x192,
                          bool night_star_grass) {
    if (bgr_320x192.empty() || bgr_320x192.channels() < 3 ||
        sand_seed_320x192.empty() || sand_seed_320x192.channels() != 1 ||
        valid_mask_320x192.empty() || valid_mask_320x192.channels() != 1) {
        return Image::from_view(sand_seed_320x192);
    }
    const int w = bgr_320x192.width();
    const int h = bgr_320x192.height();
    if (sand_seed_320x192.width() != w || sand_seed_320x192.height() != h ||
        valid_mask_320x192.width() != w || valid_mask_320x192.height() != h) {
        return Image::from_view(sand_seed_320x192);
    }
    const bool has_excl = (!exclude_mask_320x192.empty() && exclude_mask_320x192.channels() == 1 &&
                           exclude_mask_320x192.width() == w && exclude_mask_320x192.height() == h);

    Image healed(w, h, 1, 0);
    int seed_px = 0;
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* sr = sand_seed_320x192.row(y);
        const std::uint8_t* vr = valid_mask_320x192.row(y);
        const std::uint8_t* er = has_excl ? exclude_mask_320x192.row(y) : nullptr;
        std::uint8_t* dst = healed.row(y);
        for (int x = 0; x < w; ++x) {
            if (vr[x] != 0 && sr[x] != 0 && (er == nullptr || er[x] == 0)) {
                dst[x] = 255;
                ++seed_px;
            }
        }
    }
    // 仅在沙滩种子 >= 600 px 时才启用 Lab 空洞修复，防止无真沙滩时误扩岩石或地面。
    if (seed_px < 600) {
        return healed;
    }

    const int ch = bgr_320x192.channels();
    std::vector<double> seed_l;
    std::vector<double> seed_a;
    std::vector<double> seed_b;
    seed_l.reserve(static_cast<std::size_t>(seed_px));
    seed_a.reserve(static_cast<std::size_t>(seed_px));
    seed_b.reserve(static_cast<std::size_t>(seed_px));
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* hr = healed.row(y);
        const std::uint8_t* br = bgr_320x192.row(y);
        for (int x = 0; x < w; ++x) {
            if (hr[x] == 0) continue;
            const std::uint8_t* p = br + static_cast<std::size_t>(x) * static_cast<std::size_t>(ch);
            double fl = 0.0, fa = 0.0, fb = 0.0;
            bgr_to_lab_pixel(p[0], p[1], p[2], fl, fa, fb);
            // 与 OpenCV uint8 Lab 标定公差对齐：L∈[0,255], a/b∈[0,255]。
            seed_l.push_back(std::clamp(fl * 2.55, 0.0, 255.0));
            seed_a.push_back(std::clamp(fa + 128.0, 0.0, 255.0));
            seed_b.push_back(std::clamp(fb + 128.0, 0.0, 255.0));
        }
    }
    const double med_l = median(std::move(seed_l));
    const double med_a = median(std::move(seed_a));
    const double med_b = median(std::move(seed_b));

    const Image hsv = bgr_to_hsv(bgr_320x192);
    const int avatar_cx = w / 2;
    const int avatar_cy = static_cast<int>(std::lround(static_cast<double>(h) * 0.58));
    const int avatar_r = std::max(6, static_cast<int>(std::lround(static_cast<double>(w) * 0.038)));
    const int avatar_r2 = avatar_r * avatar_r;

    Image heal_cand(w, h, 1, 0);
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* vr = valid_mask_320x192.row(y);
        const std::uint8_t* er = has_excl ? exclude_mask_320x192.row(y) : nullptr;
        const std::uint8_t* hr = healed.row(y);
        const std::uint8_t* br = bgr_320x192.row(y);
        const std::uint8_t* hsvr = hsv.row(y);
        std::uint8_t* cr = heal_cand.row(y);
        const int dy = y - avatar_cy;
        for (int x = 0; x < w; ++x) {
            if (vr[x] == 0 || hr[x] != 0 || (er != nullptr && er[x] != 0)) continue;
            const int dx = x - avatar_cx;
            if (dx * dx + dy * dy <= avatar_r2) continue;

            const std::uint8_t* p = br + static_cast<std::size_t>(x) * static_cast<std::size_t>(ch);
            const int b = p[0];
            const int g = p[1];
            const int r = p[2];
            const int hv = hsvr[x * 3 + 0];
            const int sv = hsvr[x * 3 + 1];
            const int vv = hsvr[x * 3 + 2];

            // 排斥真绿草 / 夜星草、深蓝海、暗影、高亮白浪/雪地。
            if (is_beach_true_green_grass_pixel(b, g, r, hv, sv, vv, night_star_grass)) continue;
            const bool is_deep_blue_sea = (hv >= 90 && hv <= 130 && sv >= 115 && (b - r) >= 24);
            const bool is_dark_shadow = (vv < 48);
            const bool is_white_surf = (vv >= 205 && sv <= 35) ||
                                       (vv >= 175 && sv <= 32 && r >= 120 &&
                                        (b - r) >= -10 && (g - r) >= -5 && (b - g) >= -18);
            if (is_deep_blue_sea || is_dark_shadow || is_white_surf) continue;

            double fl = 0.0, fa = 0.0, fb = 0.0;
            bgr_to_lab_pixel(p[0], p[1], p[2], fl, fa, fb);
            const double lu = std::clamp(fl * 2.55, 0.0, 255.0);
            const double au = std::clamp(fa + 128.0, 0.0, 255.0);
            const double bu = std::clamp(fb + 128.0, 0.0, 255.0);
            if (std::abs(lu - med_l) <= 52.0 &&
                std::abs(au - med_a) <= 18.0 &&
                std::abs(bu - med_b) <= 32.0) {
                cr[x] = 255;
            }
        }
    }

    // 仅吸纳与真实沙滩种子连通（含 2px 细缝桥接）的 Lab 邻近像素，杜绝跨草地误填远方米黄建筑。
    const Image seed_frontier = dilate_box_fast(healed.view(), 2);
    std::vector<std::uint8_t> vis(static_cast<std::size_t>(w * h), 0);
    std::vector<int> q;
    q.reserve(static_cast<std::size_t>(w * h / 8));
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* cr = heal_cand.row(y);
        const std::uint8_t* fr = seed_frontier.row(y);
        for (int x = 0; x < w; ++x) {
            if (cr[x] != 0 && fr[x] != 0) {
                const int idx = y * w + x;
                vis[static_cast<std::size_t>(idx)] = 1;
                q.push_back(idx);
            }
        }
    }
    for (std::size_t head = 0; head < q.size(); ++head) {
        const int idx = q[head];
        const int cx = idx % w;
        const int cy = idx / w;
        healed.row(cy)[cx] = 255;
        for (int dy = -1; dy <= 1; ++dy) {
            const int ny = cy + dy;
            if (ny < 0 || ny >= h) continue;
            const std::uint8_t* cr = heal_cand.row(ny);
            for (int dx = -1; dx <= 1; ++dx) {
                if (dx == 0 && dy == 0) continue;
                const int nx = cx + dx;
                if (nx < 0 || nx >= w) continue;
                const int nidx = ny * w + nx;
                if (vis[static_cast<std::size_t>(nidx)] == 0 && cr[nx] != 0) {
                    vis[static_cast<std::size_t>(nidx)] = 1;
                    q.push_back(nidx);
                }
            }
        }
    }
    return healed;
}

CoastalSceneSegment build_coastal_scene_from_onnx_seg(const ImageView& frame_bgr,
                                                      const CoastalSegResult& seg,
                                                      const CoordMapper* mapper,
                                                      const BeachSegResult* beach_seg_res) {
    CoastalSceneSegment out{};
    if (frame_bgr.empty() || frame_bgr.channels() < 3 || seg.ocean_mask.empty() || seg.pier_mask.empty()) {
        out.fallback_reason = CoastalSegFallbackReason::InferenceFailed;
        return out;
    }

    const Image hud_valid = build_hud_valid_mask_small(kWorkW, kWorkH, /*bazaar_layout=*/false, mapper);
    const int total_valid = std::max(1, count_nonzero(hud_valid.view()));

    Image ocean_m = (seg.ocean_mask.width() == kWorkW && seg.ocean_mask.height() == kWorkH)
                        ? seg.ocean_mask.clone()
                        : resize(seg.ocean_mask.view(), kWorkW, kWorkH, InterpMode::Nearest);
    Image pier_m = (seg.pier_mask.width() == kWorkW && seg.pier_mask.height() == kWorkH)
                       ? seg.pier_mask.clone()
                       : resize(seg.pier_mask.view(), kWorkW, kWorkH, InterpMode::Nearest);
    int ocean_px = 0;
    int pier_px = 0;
    for (int y = 0; y < kWorkH; ++y) {
        const std::uint8_t* vr = hud_valid.row(y);
        std::uint8_t* orow = ocean_m.row(y);
        std::uint8_t* prow = pier_m.row(y);
        for (int x = 0; x < kWorkW; ++x) {
            if (vr[x] == 0) {
                orow[x] = 0;
                prow[x] = 0;
            } else {
                if (orow[x] != 0) ++ocean_px;
                if (prow[x] != 0) ++pier_px;
            }
        }
    }

    out.from_onnx = true;
    out.used_coastal_seg_onnx = true;
    out.fallback_reason = CoastalSegFallbackReason::None;
    out.ocean.from_onnx = true;
    out.ocean.mask_small = std::move(ocean_m);
    out.ocean.ocean_area_720 = static_cast<int>(std::lround(ocean_px * kAreaTo720));
    out.ocean.strict_area_720 = out.ocean.ocean_area_720;
    out.ocean.ocean_ratio = static_cast<double>(ocean_px) / static_cast<double>(total_valid);
    out.ocean.mode = (out.ocean.ocean_area_720 >= 8000)
                         ? OceanLightingMode::DeepOcean
                         : OceanLightingMode::None;
    out.raw_deep_mask_small = out.ocean.mask_small.clone();
    out.raw_deep_ocean_ratio = out.ocean.ocean_ratio;
    out.pier_mask_small = std::move(pier_m);
    out.pier_ratio = static_cast<double>(pier_px) / static_cast<double>(total_valid);

    // ONNX 推理成功时默认信任模型输出的海面与木码头掩膜（仅施加 HUD 遮罩），
    // 但若实帧被独立像素级判定为「夜间青绿星草内陆」（无真深海蓝锚点 + 大片青绿星草 + 暖黄五角星斑），
    // 必须彻底清零被 ONNX 误判为深海的假海洋掩膜，防止 patrol 误以为身处海岸浅滩而永远滞留内陆。
    const Image small = downsample_work(frame_bgr);
    if (!small.empty()) {
        const Image hsv = bgr_to_hsv(small.view());
        if (out.raw_deep_ocean_ratio >= 0.015 &&
            is_night_star_grass_inland_raw(small.view(), hsv.view(), out.pier_mask_small.view())) {
            out.ocean.mask_small = Image(kWorkW, kWorkH, 1, 0);
            out.ocean.pre_tidal_mask_small = Image(kWorkW, kWorkH, 1, 0);
            out.ocean.ocean_area_720 = 0;
            out.ocean.strict_area_720 = 0;
            out.ocean.ocean_ratio = 0.0;
            out.ocean.pre_tidal_ocean_ratio = 0.0;
            out.ocean.mode = OceanLightingMode::None;
            out.raw_deep_mask_small = Image(kWorkW, kWorkH, 1, 0);
            out.raw_deep_ocean_ratio = 0.0;
            out.tidal_mask_small = Image(kWorkW, kWorkH, 1, 0);
            out.tidal_ratio = 0.0;
            out.on_tidal_flat = false;
        } else if (out.raw_deep_ocean_ratio > 0.0) {
            // R126: 即使画面仍包含真海，也逐像素剔除被 ONNX 误分割进海面掩膜的纯绿草像素
            // （H∈[36,78], S>=80, V>=45, G-R>=12, G-B>=14），防止岸边草坪拉偏海岸线引导角色钻进草地。
            int kept_ocean_px = 0;
            for (int y = 0; y < kWorkH; ++y) {
                const std::uint8_t* br = small.row(y);
                const std::uint8_t* hr = hsv.row(y);
                std::uint8_t* orow = out.ocean.mask_small.row(y);
                std::uint8_t* drow = out.raw_deep_mask_small.row(y);
                for (int x = 0; x < kWorkW; ++x) {
                    if (orow[x] == 0) continue;
                    const int b = br[x * 3 + 0];
                    const int g = br[x * 3 + 1];
                    const int r = br[x * 3 + 2];
                    const int h = hr[x * 3 + 0];
                    const int s = hr[x * 3 + 1];
                    const int v = hr[x * 3 + 2];
                    if (h >= 36 && h <= 78 && s >= 80 && v >= 45 && (g - r) >= 12 && (g - b) >= 14) {
                        orow[x] = 0;
                        drow[x] = 0;
                    } else {
                        ++kept_ocean_px;
                    }
                }
            }
            if (kept_ocean_px < ocean_px) {
                out.ocean.ocean_area_720 = static_cast<int>(std::lround(kept_ocean_px * kAreaTo720));
                out.ocean.strict_area_720 = out.ocean.ocean_area_720;
                out.ocean.ocean_ratio = static_cast<double>(kept_ocean_px) / static_cast<double>(total_valid);
                out.raw_deep_ocean_ratio = out.ocean.ocean_ratio;
                out.ocean.mode = (out.ocean.ocean_area_720 >= 8000)
                                     ? OceanLightingMode::DeepOcean
                                     : OceanLightingMode::None;
            }
        }
        int grass_cnt = 0;
        int snow_cnt = 0;
        for (int y = 0; y < kWorkH; ++y) {
            const std::uint8_t* vr = hud_valid.row(y);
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
                if (h >= 34 && h <= 74 && s >= 75 && v >= 55 && g >= r + 8 && g >= b + 12) ++grass_cnt;
                if (v >= 150 && s < 60 && b >= r - 6 && b >= g - 6) ++snow_cnt;
            }
        }
        const double grass_r = static_cast<double>(grass_cnt) / static_cast<double>(total_valid);
        const double cool_snow_r = static_cast<double>(snow_cnt) / static_cast<double>(total_valid);
        detect_connected_tidal_flat(small.view(), hsv.view(), hud_valid.view(), grass_r, cool_snow_r,
                                    /*allow_nav_merge=*/false, out);
    }
    populate_inland_surface_ratios(frame_bgr, mapper, out);
    if (beach_seg_res != nullptr && !beach_seg_res->class_mask.empty()) {
        fuse_beach_seg_into_coastal_scene(frame_bgr, *beach_seg_res, mapper, out);
    }
    return out;
}

void apply_beach_seg_synergy_if_needed(const ImageView& frame_bgr,
                                       CoastalSceneSegment& scene,
                                       const BeachSegmenterAI* beach_seg,
                                       const CoordMapper* mapper,
                                       bool force_beach_seg) {
    if (!scene.used_coastal_seg_onnx || scene.used_beach_seg_onnx) {
        return;
    }
    if (!should_trigger_beach_seg_synergy(frame_bgr, scene, beach_seg, force_beach_seg)) {
        return;
    }
    // 严格串行调用 beach_seg（严禁 std::async 并发超配 budget==1 单核硬上限）。
    if (const auto bseg = beach_seg->segment(frame_bgr, BeachSegmenterAI::kInputW, BeachSegmenterAI::kInputH);
        bseg.has_value() && !bseg->class_mask.empty()) {
        fuse_beach_seg_into_coastal_scene(frame_bgr, *bseg, mapper, scene);
    }
}

CoastalSceneSegment segment_coastal_scene(const ImageView& frame_bgr,
                                          const CoastalSegmenterAI* seg_ai,
                                          const CoordMapper* mapper,
                                          bool allow_onnx,
                                          const BeachSegmenterAI* beach_seg,
                                          bool force_beach_seg) {
    CoastalSceneSegment out{};
    if (frame_bgr.empty() || frame_bgr.channels() < 3) {
        out.fallback_reason = allow_onnx ? CoastalSegFallbackReason::ModelNotReady
                                         : CoastalSegFallbackReason::OnnxDisabled;
        return out;
    }

    CoastalSegFallbackReason fb_reason = CoastalSegFallbackReason::ModelNotReady;
    if (!allow_onnx) {
        fb_reason = CoastalSegFallbackReason::OnnxDisabled;
    } else if (seg_ai != nullptr && seg_ai->ready()) {
        if (const auto seg = seg_ai->segment(frame_bgr, kWorkW, kWorkH, 0.50, 0.50);
            seg.has_value() && !seg->ocean_mask.empty() && !seg->pier_mask.empty()) {
            CoastalSceneSegment scene = build_coastal_scene_from_onnx_seg(frame_bgr, *seg, mapper, nullptr);
            apply_beach_seg_synergy_if_needed(frame_bgr, scene, beach_seg, mapper, force_beach_seg);
            return scene;
        }
        fb_reason = CoastalSegFallbackReason::InferenceFailed;
    }

    // 显式关闭 ONNX、模型未就绪或推理失败时无缝回退纯 C++ 海面与木码头分割，并记录可观测回退原因。
    out.ocean = segment_open_ocean(frame_bgr, mapper);
    if (out.ocean.used_tidal_branch) {
        out.raw_deep_mask_small = out.ocean.pre_tidal_mask_small.clone();
        out.raw_deep_ocean_ratio = out.ocean.pre_tidal_ocean_ratio;
        out.used_tidal_fallback = true;
    } else {
        out.raw_deep_mask_small = out.ocean.mask_small.clone();
        out.raw_deep_ocean_ratio = out.ocean.ocean_ratio;
    }
    refine_nearshore_and_tidal_masks(frame_bgr, mapper, out);
    if (out.ocean.ocean_ratio >= 0.03) {
        out.pier_mask_small = segment_wooden_pier(frame_bgr, out.ocean.mask_small.view());
    } else {
        out.pier_mask_small = Image(kWorkW, kWorkH, 1, 0);
    }
    const int pier_px = count_nonzero(out.pier_mask_small.view());
    out.pier_ratio = static_cast<double>(pier_px) / static_cast<double>(kWorkW * kWorkH);
    out.from_onnx = false;
    out.used_coastal_seg_onnx = false;
    out.ocean.from_onnx = false;
    out.fallback_reason = fb_reason;
    populate_inland_surface_ratios(frame_bgr, mapper, out);
    return out;
}

OceanSegmentResult build_fish_shadow_ocean_mask(const CoastalSceneSegment& sc) {
    OceanSegmentResult fo = sc.ocean;
    // 鱼影只在真正的海面生成：优先使用纯深海 raw_deep_mask_small，其次 pre_tidal_mask_small，最后才用 ocean.mask_small。
    if (!sc.raw_deep_mask_small.empty() && sc.raw_deep_mask_small.channels() == 1) {
        fo.mask_small = sc.raw_deep_mask_small.clone();
        fo.ocean_ratio = sc.raw_deep_ocean_ratio;
    } else if (!sc.ocean.pre_tidal_mask_small.empty() && sc.ocean.pre_tidal_mask_small.channels() == 1) {
        fo.mask_small = sc.ocean.pre_tidal_mask_small.clone();
        fo.ocean_ratio = sc.ocean.pre_tidal_ocean_ratio;
    } else if (!sc.ocean.mask_small.empty() && sc.ocean.mask_small.channels() == 1) {
        fo.mask_small = sc.ocean.mask_small.clone();
    }

    if (fo.mask_small.empty() || fo.mask_small.channels() != 1) {
        return fo;
    }

    const int mw = fo.mask_small.width();
    const int mh = fo.mask_small.height();
    bool subtracted_non_fish = false;
    auto subtract_mask = [&](const ImageView& m) {
        if (m.empty() || m.channels() != 1) return;
        Image resized_owned;
        ImageView mv = m;
        if (mv.width() != mw || mv.height() != mh) {
            resized_owned = resize(m, mw, mh, InterpMode::Nearest);
            mv = resized_owned.view();
        }
        for (int y = 0; y < mh; ++y) {
            const std::uint8_t* mr = mv.row(y);
            std::uint8_t* dst = fo.mask_small.row(y);
            for (int x = 0; x < mw; ++x) {
                if (mr[x] != 0) {
                    if (dst[x] != 0) {
                        dst[x] = 0;
                    }
                    subtracted_non_fish = true;
                }
            }
        }
    };

    // 严格扣除所有浅滩与沙滩掩膜，杜绝浅滩/沙滩误判鱼影。
    subtract_mask(sc.tidal_mask_small.view());
    subtract_mask(sc.beach_shoal_mask_small.view());
    subtract_mask(sc.beach_sand_mask_small.view());

    const int kept_px = count_nonzero(fo.mask_small.view());
    const double total_px = std::max(1.0, static_cast<double>(mw * mh));
    fo.ocean_area_720 = static_cast<int>(std::lround(kept_px * kAreaTo720));
    fo.strict_area_720 = fo.ocean_area_720;
    fo.ocean_ratio = std::min(fo.ocean_ratio, static_cast<double>(kept_px) / total_px);
    if (kept_px == 0) {
        fo.ocean_ratio = 0.0;
        fo.mode = OceanLightingMode::None;
    } else if (fo.ocean_ratio <= 0.0) {
        fo.ocean_ratio = static_cast<double>(kept_px) / total_px;
    }
    if (subtracted_non_fish || sc.used_tidal_fallback || sc.used_beach_seg_onnx || sc.ocean.used_tidal_branch) {
        // 阻止下游在纯 CV 路径里通过 segment_fish_water_candidates 把青绿浅滩再次补回鱼影水域。
        fo.used_tidal_branch = true;
    }
    return fo;
}

Image build_coastal_non_fish_exclusion_mask(const CoastalSceneSegment& sc,
                                            const ImageView& frame_bgr,
                                            const CoordMapper* mapper) {
    Image excl(kWorkW, kWorkH, 1, 0);
    bool any_marked = false;
    auto merge_mask = [&](const ImageView& m) {
        if (m.empty() || m.channels() != 1) return;
        Image resized_owned;
        ImageView mv = m;
        if (mv.width() != kWorkW || mv.height() != kWorkH) {
            resized_owned = resize(m, kWorkW, kWorkH, InterpMode::Nearest);
            mv = resized_owned.view();
        }
        for (int y = 0; y < kWorkH; ++y) {
            const std::uint8_t* src = mv.row(y);
            std::uint8_t* dst = excl.row(y);
            for (int x = 0; x < kWorkW; ++x) {
                if (src[x] != 0) {
                    dst[x] = 255;
                    any_marked = true;
                }
            }
        }
    };

    merge_mask(sc.pier_mask_small.view());
    merge_mask(sc.tidal_mask_small.view());
    merge_mask(sc.beach_shoal_mask_small.view());
    merge_mask(sc.beach_sand_mask_small.view());

    // 未触发 beach_seg 时（如高海面帧率保护快路或纯 CV 回退），用帧像素在非深海区补齐大块暖色沙滩排斥，
    // 严格要求连通面积 >= 3500px@720p 且不在深海掩膜内，绝不误伤深海中的金鱼描边小洞。
    if (!sc.used_beach_seg_onnx && !frame_bgr.empty() && frame_bgr.channels() >= 3) {
        const ImageView deep_ref =
            (!sc.raw_deep_mask_small.empty() && sc.raw_deep_mask_small.channels() == 1)
                ? sc.raw_deep_mask_small.view()
                : ((!sc.ocean.pre_tidal_mask_small.empty() && sc.ocean.pre_tidal_mask_small.channels() == 1)
                       ? sc.ocean.pre_tidal_mask_small.view()
                       : sc.ocean.mask_small.view());
        Image deep_owned;
        ImageView deep_v = deep_ref;
        if (!deep_v.empty() && (deep_v.width() != kWorkW || deep_v.height() != kWorkH)) {
            deep_owned = resize(deep_v, kWorkW, kWorkH, InterpMode::Nearest);
            deep_v = deep_owned.view();
        }
        const Image small = downsample_work(frame_bgr);
        if (!small.empty()) {
            const Image hsv = bgr_to_hsv(small.view());
            const Image valid = build_hud_valid_mask_small(kWorkW, kWorkH, /*bazaar_layout=*/false, mapper);
            Image sand_cand(kWorkW, kWorkH, 1, 0);
            for (int y = 0; y < kWorkH; ++y) {
                const std::uint8_t* vr = valid.row(y);
                const std::uint8_t* dr = (!deep_v.empty()) ? deep_v.row(y) : nullptr;
                const std::uint8_t* br = small.row(y);
                const std::uint8_t* hr = hsv.row(y);
                std::uint8_t* dst = sand_cand.row(y);
                for (int x = 0; x < kWorkW; ++x) {
                    if (vr[x] == 0) continue;
                    if (dr != nullptr && dr[x] != 0) continue;
                    const int b = br[x * 3 + 0];
                    const int g = br[x * 3 + 1];
                    const int r = br[x * 3 + 2];
                    const int h = hr[x * 3 + 0];
                    const int s = hr[x * 3 + 1];
                    const int v = hr[x * 3 + 2];
                    // 干/湿暖沙滩（排除冷蓝海、鲜绿草地与深暗影）。
                    const bool is_warm_sand =
                        (v >= 95 && s >= 12 && s <= 155 &&
                         h >= 8 && h <= 34 &&
                         (r - b) >= 12 && (g - b) >= 6 &&
                         !(h >= 34 && g >= r + 8 && g >= b + 12));
                    if (is_warm_sand) {
                        dst[x] = 255;
                    }
                }
            }
            const int min_sand_px = area_from_720(3500);
            if (count_nonzero(sand_cand.view()) >= min_sand_px) {
                Image opened = erode_binary(sand_cand.view(), make_rect_kernel(3, 3).view());
                opened = dilate_binary(opened.view(), make_rect_kernel(3, 3).view());
                Image filtered = filter_components_custom(
                    opened.view(), [&](const ComponentStat& st, const std::vector<int>&) {
                        return st.area >= min_sand_px;
                    });
                merge_mask(filtered.view());
            }
        }
    }

    return any_marked ? excl : Image{};
}

Image segment_fish_water_candidates(const ImageView& frame_bgr,
                                    const OceanSegmentResult* cached_ocean,
                                    const CoordMapper* mapper,
                                    const ImageView& exclusion_mask_small) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return {};
    OceanSegmentResult owned;
    const OceanSegmentResult& base = cached_ocean ? *cached_ocean : (owned = segment_open_ocean(frame_bgr, mapper));
    const Image small = downsample_work(frame_bgr);
    const Image hsv = bgr_to_hsv(small.view());
    const Image valid = build_hud_valid_mask_small(kWorkW, kWorkH, false, mapper);

    Image excl_owned;
    ImageView excl_v;
    if (!exclusion_mask_small.empty() && exclusion_mask_small.channels() == 1) {
        if (exclusion_mask_small.width() == kWorkW && exclusion_mask_small.height() == kWorkH) {
            excl_v = exclusion_mask_small;
        } else {
            excl_owned = resize(exclusion_mask_small, kWorkW, kWorkH, InterpMode::Nearest);
            excl_v = excl_owned.view();
        }
    }

    Image extra(kWorkW, kWorkH, 1, 0);
    for (int y = 0; y < kWorkH; ++y) {
        const std::uint8_t* vr = valid.row(y);
        const std::uint8_t* er = excl_v.empty() ? nullptr : excl_v.row(y);
        const std::uint8_t* br = small.row(y);
        const std::uint8_t* hr = hsv.row(y);
        std::uint8_t* dst = extra.row(y);
        for (int x = 0; x < kWorkW; ++x) {
            if (vr[x] == 0) continue;
            if (er != nullptr && er[x] != 0) continue;
            const int b = br[x * 3 + 0];
            const int g = br[x * 3 + 1];
            const int r = br[x * 3 + 2];
            const int h = hr[x * 3 + 0];
            const int s = hr[x * 3 + 1];
            const int v = hr[x * 3 + 2];
            const double r_over_max = static_cast<double>(r) / std::max({b, g, 1});
            const bool raw_teal = (h >= 91 && h <= 125 && s >= 145 && v >= 38 &&
                                   r_over_max <= 0.36 && (b - g) >= 1 && (b - r) >= 40);
            const bool raw_emerald = (base.warm_ctx_ratio >= 0.10 &&
                                      h >= 80 && h <= 92 && s >= 140 && v >= 110 &&
                                      r_over_max <= 0.41 && (b - r) >= 42 && (g - r) >= 48);
            if (raw_teal || raw_emerald) {
                dst[x] = 255;
            }
        }
    }
    extra = clean_water_mask(extra.view(), 3, 6000, 15, 16000);
    Image merged = or_binary(base.mask_small.view(), extra.view());
    if (!excl_v.empty() && !merged.empty() && merged.channels() == 1) {
        Image excl_m_owned;
        ImageView emv = excl_v;
        if (emv.width() != merged.width() || emv.height() != merged.height()) {
            excl_m_owned = resize(excl_v, merged.width(), merged.height(), InterpMode::Nearest);
            emv = excl_m_owned.view();
        }
        for (int y = 0; y < merged.height(); ++y) {
            const std::uint8_t* er = emv.row(y);
            std::uint8_t* mr = merged.row(y);
            for (int x = 0; x < merged.width(); ++x) {
                if (er[x] != 0) mr[x] = 0;
            }
        }
    }
    return merged;
}

Image extend_ocean_with_surf(const ImageView& bgr_frame,
                             const ImageView& ocean_mask,
                             const ImageView& pier_mask) {
    if (ocean_mask.empty()) {
        return {};
    }
    if (ocean_mask.channels() != 1 || bgr_frame.empty() || bgr_frame.channels() < 3) {
        return Image::from_view(ocean_mask);
    }

    const int w = ocean_mask.width();
    const int h = ocean_mask.height();
    const double total_px = static_cast<double>(w) * static_cast<double>(h);
    constexpr double kMinOceanRatio = 15000.0 / (1280.0 * 720.0);
    const int orig_nz = count_nonzero(ocean_mask);
    if (orig_nz <= 0 || static_cast<double>(orig_nz) < kMinOceanRatio * total_px) {
        return Image::from_view(ocean_mask);
    }

    Image bgr_owned;
    ImageView bgr_s = bgr_frame;
    if (bgr_frame.width() != w || bgr_frame.height() != h) {
        bgr_owned = resize(bgr_frame, w, h, InterpMode::Area);
        bgr_s = bgr_owned.view();
    }
    const int ch = bgr_s.channels();

    // 提取冷色/中性高亮白浪（排除暖沙滩、草地与暗影）。
    Image cool_surf(w, h, 1, 0);
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* br = bgr_s.row(y);
        std::uint8_t* dst = cool_surf.row(y);
        for (int x = 0; x < w; ++x) {
            const std::uint8_t* p = br + static_cast<std::size_t>(x) * static_cast<std::size_t>(ch);
            const int b = p[0];
            const int g = p[1];
            const int r = p[2];
            const int v = std::max({b, g, r});
            const bool bright_white_surf =
                (v >= 175 && r >= 120 && (b - r) >= -10 && (g - r) >= -5 && (b - g) >= -18);
            // 夜间极低画质下浪花呈冷蓝白色（实测 B≈135..207, R≈75..150, B-R>=16, B>=G-4），不会命中 B-R<16 的冷白雪地或夜沙滩。
            const bool night_cool_surf =
                (v >= 132 && b >= 120 && r >= 55 && (b - r) >= 18 && (b - g) >= -4 && (g - r) >= -6);
            if (bright_white_surf || night_cool_surf) {
                dst[x] = 255;
            }
        }
    }

    Image pier_owned;
    ImageView pier_s;
    const bool has_pier = !pier_mask.empty() && pier_mask.channels() == 1;
    if (has_pier) {
        if (pier_mask.width() == w && pier_mask.height() == h) {
            pier_s = pier_mask;
        } else {
            pier_owned = resize(pier_mask, w, h, InterpMode::Nearest);
            pier_s = pier_owned.view();
        }
    }

    const int avatar_cx = w / 2;
    const int avatar_cy = static_cast<int>(static_cast<double>(h) * 0.58);
    const int avatar_r = std::max(6, static_cast<int>(static_cast<double>(w) * 0.038));
    const int avatar_r2 = avatar_r * avatar_r;

    auto mask_exclusions = [&](Image& mask) {
        if (has_pier) {
            for (int y = 0; y < h; ++y) {
                const std::uint8_t* pr = pier_s.row(y);
                std::uint8_t* mr = mask.row(y);
                for (int x = 0; x < w; ++x) {
                    if (pr[x] != 0) {
                        mr[x] = 0;
                    }
                }
            }
        }
        // 屏蔽角色剪影圆，防止白色/青色时装将浪花桥接到内陆白块。
        const int y0 = std::max(0, avatar_cy - avatar_r);
        const int y1 = std::min(h - 1, avatar_cy + avatar_r);
        const int x0 = std::max(0, avatar_cx - avatar_r);
        const int x1 = std::min(w - 1, avatar_cx + avatar_r);
        for (int y = y0; y <= y1; ++y) {
            const int dy = y - avatar_cy;
            std::uint8_t* mr = mask.row(y);
            for (int x = x0; x <= x1; ++x) {
                const int dx = x - avatar_cx;
                if (dx * dx + dy * dy <= avatar_r2) {
                    mr[x] = 0;
                }
            }
        }
    };
    mask_exclusions(cool_surf);

    // 用精确 O(W*H) L2 欧氏距离场构建近海扩张带。
    // 0.03*w 是「掩膜宽度比例」：320x180 工作掩膜上约 9.6px（720p 约 38px），只并入紧贴水线的浪花；
    // 0.125*w 会把轨道基准推到白浪外缘（720p 最多 160px），导致巡海角色离真实水线过远。
    const std::vector<float> dist = compute_edt_l2(ocean_mask);
    if (dist.size() != static_cast<std::size_t>(w) * static_cast<std::size_t>(h)) {
        return Image::from_view(ocean_mask);
    }
    constexpr float kNearSurfExpandWidthFrac = 0.03f;
    const float max_near_dist = kNearSurfExpandWidthFrac * static_cast<float>(w);
    const int ground_y0 = std::clamp(static_cast<int>(std::lround(h * 0.30)), 0, std::max(0, h - 1));
    int far_ground_total = 0;
    int far_ground_cool = 0;

    Image cand(w, h, 1, 0);
    int cand_cnt = 0;
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* sr = cool_surf.row(y);
        std::uint8_t* cr = cand.row(y);
        const float* dr = dist.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        for (int x = 0; x < w; ++x) {
            if (dr[x] <= max_near_dist) {
                if (sr[x] != 0) {
                    cr[x] = 255;
                    ++cand_cnt;
                }
            } else if (y >= ground_y0) {
                ++far_ground_total;
                if (sr[x] != 0) {
                    ++far_ground_cool;
                }
            }
        }
    }

    // 冬季内陆雪地防护：远离水域的地面区域（y>=30%）若大面积呈冷白色（>=16%），
    // 说明处于雪地环境而非暖沙滩，禁止将连通白雪泛洪为“近海白浪”，防止雪河被 0 秒误判海边。
    if (far_ground_total > 0 &&
        static_cast<double>(far_ground_cool) >= 0.16 * static_cast<double>(far_ground_total)) {
        return Image::from_view(ocean_mask);
    }

    const int min_cand = std::max(
        40, static_cast<int>(std::lround(total_px * 400.0 / (640.0 * 360.0))));
    if (cand_cnt < min_cand) {
        return Image::from_view(ocean_mask);
    }

    const int close_k = (w <= 400) ? 3 : 5;
    const Image close_ker = make_ellipse_kernel(close_k, close_k);
    cand = dilate_binary(cand.view(), close_ker.view());
    cand = erode_binary(cand.view(), close_ker.view());
    // 闭运算后再次保护木码头与角色剪影，杜绝边缘回渗。
    mask_exclusions(cand);

    const Image union_mask = or_binary(ocean_mask, cand.view());
    return filter_components_custom(
        union_mask.view(), [&](const ComponentStat&, const std::vector<int>& pts) {
            for (int idx : pts) {
                if (ocean_mask.row(idx / w)[idx % w] != 0) {
                    return true;
                }
            }
            return false;
        });
}

} // namespace petit
