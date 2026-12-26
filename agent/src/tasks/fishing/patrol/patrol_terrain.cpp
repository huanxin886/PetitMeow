#include "patrol_internal.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

namespace petit {

namespace detail {

bool DockTrapFailureWindow::record_failed_bypass(const PierObstacleState* post_failure,
                                                  double observed_s) {
    if (post_failure == nullptr ||
        (post_failure->under_feet_px < 1500 && post_failure->near_feet_px < 6000 &&
         post_failure->total_px < 40000)) {
        reset();
        return false;
    }
    if (last_failure_s_.has_value() && observed_s - *last_failure_s_ <= 45.0) {
        reset();
        return true;
    }
    last_failure_s_ = observed_s;
    return false;
}

bool has_classic_startup_inland_evidence(const CoastalSceneSegment& classic_scene) {
    // 否决强草地或强冬季高亮冷白雪地、低沙滩且经典路径完全没有近海依据的内陆场景
    // （修复冬季浅蓝雪地广场被 ONNX 误判为 19%~31% 海洋而跳过地图寻路的问题）。
    // 单独缺水、缺 beach_seg 模型或暗光低置信度仍绝不否决海岸。
    const bool strong_inland_cover =
        classic_scene.inland_grass_ratio >= 0.55 ||
        classic_scene.inland_snow_ratio >= 0.45 ||
        (classic_scene.inland_grass_ratio + classic_scene.inland_snow_ratio) >= 0.55;
    return !classic_scene.used_coastal_seg_onnx &&
           strong_inland_cover &&
           classic_scene.beach_sand_ratio < 0.12 &&
           classic_scene.ocean.ocean_ratio < 0.015 &&
           classic_scene.raw_deep_ocean_ratio < 0.015 &&
           !classic_scene.on_tidal_flat && classic_scene.tidal_ratio < 0.05;
}

bool should_abort_inland_bypass_for_terrain(const ImageView& frame_bgr,
                                            const CoastalSceneSegment& scene,
                                            double effective_ocean_ratio,
                                            bool blind_bridge_mode) {
    // 站在连通赶海浅滩或仍清晰可见大面积海面时豁免，防止绿松石海葵浅滩被误判为内陆草地；
    // 若仅视野远侧存在浅水带（on_tidal_flat=false）且非浅滩陆地区已出现高草/高雪，绝不豁免真内陆草地。
    if (scene.on_tidal_flat) {
        return false;
    }
    if (scene.tidal_ratio >= 0.05 && scene.inland_grass_ratio < 0.25 && scene.inland_snow_ratio < 0.25) {
        return false;
    }
    if (effective_ocean_ratio >= 0.14 && scene.raw_deep_ocean_ratio >= 0.08) {
        return false;
    }
    if (effective_ocean_ratio < 0.14 &&
        petit::coastal::is_inland_boundary_exceeded(scene, effective_ocean_ratio, 0.0)) {
        return true;
    }

    const double grass_thr = blind_bridge_mode ? 0.16 : 0.22;
    const double snow_thr = blind_bridge_mode ? 0.24 : 0.30;
    // 高草/高雪墙零豁免；若处于大面积开阔平沙滩（beach_sand_ratio >= 0.35）且非高草/高雪，
    // 桥身短暂遮海（oc < 0.08）时先经脚下近地采样复核，确认脚底无真绿草与真冷白雪才免除误早停。
    const bool high_inland_wall = (scene.inland_grass_ratio >= 0.30 || scene.inland_snow_ratio >= 0.35);
    const bool has_frame = (!frame_bgr.empty() && frame_bgr.channels() >= 3);
    const bool low_ocean_window = (effective_ocean_ratio < 0.08 && scene.raw_deep_ocean_ratio < 0.05);
    const bool moderate_inland_hit =
        low_ocean_window && (scene.inland_grass_ratio >= grass_thr || scene.inland_snow_ratio >= snow_thr);
    if (low_ocean_window && high_inland_wall) {
        return true;
    }
    if (moderate_inland_hit && !(scene.beach_sand_ratio >= 0.35 && has_frame)) {
        return true;
    }

    if (!has_frame || effective_ocean_ratio >= 0.10 || scene.raw_deep_ocean_ratio >= 0.12) {
        return false;
    }

    // 采样角色脚下与近前地面（严格左右对称，排除居中角色剪影圆与已验证连通浅滩掩膜），
    // 一旦脚底踏入真绿草地或高亮冷白雪地立刻早停。
    constexpr int kW = 320;
    constexpr int kH = 180;
    const Image bgr24 = to_bgr24(frame_bgr);
    if (bgr24.empty()) {
        return moderate_inland_hit;
    }
    const Image small = (bgr24.width() == kW && bgr24.height() == kH)
                            ? bgr24.clone()
                            : resize(bgr24.view(), kW, kH, InterpMode::Area);
    const Image hsv = bgr_to_hsv(small.view());
    const bool has_tidal = (!scene.tidal_mask_small.empty() &&
                            scene.tidal_mask_small.width() == kW &&
                            scene.tidal_mask_small.height() == kH);

    int sampled = 0;
    int grass_hits = 0;
    int snow_hits = 0;
    constexpr int kAvatarCx = kW / 2;
    constexpr int kAvatarCy = 104;
    constexpr int kAvatarR2 = 14 * 14;
    for (int y = 82; y < 138; ++y) {
        const std::uint8_t* br = small.row(y);
        const std::uint8_t* hr = hsv.row(y);
        const std::uint8_t* tr = has_tidal ? scene.tidal_mask_small.row(y) : nullptr;
        const int dy = y - kAvatarCy;
        for (int x = 96; x < 224; ++x) {
            const int dx = x - kAvatarCx;
            if (dx * dx + dy * dy <= kAvatarR2) continue;
            if (tr != nullptr && tr[x] != 0) continue;
            ++sampled;
            const int b = br[x * 3 + 0];
            const int g = br[x * 3 + 1];
            const int r = br[x * 3 + 2];
            const int h = hr[x * 3 + 0];
            const int s = hr[x * 3 + 1];
            const int v = hr[x * 3 + 2];
            const bool is_cool_shallow = (h >= 72 && b >= r + 14);
            if (!is_cool_shallow && h >= 34 && h <= 82 && s >= 65 && v >= 45 && g >= r + 8 && g >= b + 10) {
                ++grass_hits;
            } else if (v >= 198 && s <= 35 && r >= 175 && g >= 180 && b >= 190 &&
                       b >= r - 8 && b >= g - 8) {
                ++snow_hits;
            }
        }
    }
    if (sampled < 40) {
        return moderate_inland_hit;
    }
    const double feet_grass_ratio = static_cast<double>(grass_hits) / static_cast<double>(sampled);
    const double feet_snow_ratio = static_cast<double>(snow_hits) / static_cast<double>(sampled);
    const double feet_thr = blind_bridge_mode ? 0.24 : 0.30;
    return feet_grass_ratio >= feet_thr || feet_snow_ratio >= feet_thr;
}

// 阶梯退让转向后专用的前视区黄星草地/绿草占比检测（严格左右对称，排除海洋、码头、连通浅滩与居中角色圆）：
// 专治端点 A 转向后海面落在底侧、前侧紧贴青绿星草角而整屏 inland_grass_ratio 仍未达 22% 的窄角误切问题。
namespace {

bool prepare_small_bgr_hsv(const ImageView& frame_bgr, Image& out_small, Image& out_hsv) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) {
        return false;
    }
    constexpr int kW = 320;
    constexpr int kH = 180;
    const Image bgr24 = to_bgr24(frame_bgr);
    if (bgr24.empty()) {
        return false;
    }
    out_small = (bgr24.width() == kW && bgr24.height() == kH)
                    ? bgr24.clone()
                    : resize(bgr24.view(), kW, kH, InterpMode::Area);
    out_hsv = bgr_to_hsv(out_small.view());
    return !out_small.empty() && !out_hsv.empty();
}

} // namespace

double detect_front_star_grass_ratio(const ImageView& frame_bgr,
                                     const ImageView& ocean_mask,
                                     const ImageView& pier_mask,
                                     const ImageView& tidal_mask) {
    constexpr int kW = 320;
    constexpr int kH = 180;
    Image small;
    Image hsv;
    if (!prepare_small_bgr_hsv(frame_bgr, small, hsv)) {
        return 0.0;
    }
    const bool has_ocean = (!ocean_mask.empty() && ocean_mask.width() == kW && ocean_mask.height() == kH);
    const bool has_pier = (!pier_mask.empty() && pier_mask.width() == kW && pier_mask.height() == kH);
    const bool has_tidal = (!tidal_mask.empty() && tidal_mask.width() == kW && tidal_mask.height() == kH);

    constexpr int kAvatarCx = kW / 2;
    constexpr int kAvatarCy = 98;
    constexpr int kAvatarR2 = 22 * 22;

    int valid = 0;
    int normal_grass_cnt = 0;
    int teal_turf_cnt = 0;
    int yellow_star_cnt = 0;
    for (int y = 24; y < 130; ++y) {
        const std::uint8_t* br = small.row(y);
        const std::uint8_t* hr = hsv.row(y);
        const std::uint8_t* orow = has_ocean ? ocean_mask.row(y) : nullptr;
        const std::uint8_t* prow = has_pier ? pier_mask.row(y) : nullptr;
        const std::uint8_t* trow = has_tidal ? tidal_mask.row(y) : nullptr;
        const int dy = y - kAvatarCy;
        for (int x = 24; x < kW - 24; ++x) {
            // 对称屏蔽左右底侧摇杆/鱼竿钮边缘区，确保 L/R 严格镜像等价。
            if ((x < 56 || x >= kW - 56) && y >= 96) continue;
            const int dx = x - kAvatarCx;
            if (dx * dx + dy * dy <= kAvatarR2) continue;
            if (orow != nullptr && orow[x] != 0) continue;
            if (prow != nullptr && prow[x] != 0) continue;
            if (trow != nullptr && trow[x] != 0) continue;
            ++valid;
            const int b = br[x * 3 + 0];
            const int g = br[x * 3 + 1];
            const int r = br[x * 3 + 2];
            const int h = hr[x * 3 + 0];
            const int s = hr[x * 3 + 1];
            const int v = hr[x * 3 + 2];
            const bool is_cool_shallow = (h >= 72 && b >= r + 14);
            if (!is_cool_shallow && h >= 34 && h <= 82 && s >= 65 && v >= 45 && g >= r + 8 && g >= b + 10) {
                ++normal_grass_cnt;
            }
            if (h >= 70 && h <= 100 && s >= 68 && v >= 45 && v <= 200 && (g - r) >= 16 && (b - r) >= 16) {
                ++teal_turf_cnt;
            }
            if (h >= 16 && h <= 42 && s >= 55 && v >= 105 &&
                r >= 105 && g >= 95 && (r - b) >= 22 && (g - b) >= 20 &&
                (r - g) >= -22 && (r - g) <= 38) {
                ++yellow_star_cnt;
            }
        }
    }
    if (valid < 40) {
        return 0.0;
    }
    const double teal_ratio = static_cast<double>(teal_turf_cnt) / static_cast<double>(valid);
    const double star_ratio = static_cast<double>(yellow_star_cnt) / static_cast<double>(valid);
    const bool has_star_turf = (teal_ratio >= 0.08) && (star_ratio >= 0.008 || yellow_star_cnt >= 35);
    const int eff_grass = has_star_turf ? (normal_grass_cnt + teal_turf_cnt + yellow_star_cnt) : normal_grass_cnt;
    return std::min(1.0, static_cast<double>(eff_grass) / static_cast<double>(valid));
}

InlandEscapeFrameResult detect_inland_escape_vector(const ImageView& frame_bgr,
                                                    const ImageView& pier_mask,
                                                    double fallback_angle_rad,
                                                    OceanSide last_known_side,
                                                    bool include_night_teal_turf) {
    InlandEscapeFrameResult out{};
    out.decision.walk_angle_rad = fallback_angle_rad;
    constexpr int kW = 320;
    constexpr int kH = 180;
    Image small;
    Image hsv;
    if (!prepare_small_bgr_hsv(frame_bgr, small, hsv)) {
        return out;
    }
    const bool has_pier = (!pier_mask.empty() && pier_mask.width() == kW && pier_mask.height() == kH);

    constexpr int kAvatarCx = kW / 2;
    constexpr int kAvatarCy = 98;
    constexpr int kAvatarR2 = 20 * 20;
    constexpr double kInvHalfW = 1.0 / (kW * 0.5);
    constexpr double kInvHalfH = 1.0 / (kH * 0.5);

    int valid = 0;
    int grass_cnt = 0;
    int snow_cnt = 0;
    int open_cnt = 0;
    double inland_sum_dx = 0.0;
    double inland_sum_dy = 0.0;
    double open_sum_dx = 0.0;
    double open_sum_dy = 0.0;

    for (int y = 18; y < 162; ++y) {
        const std::uint8_t* br = small.row(y);
        const std::uint8_t* hr = hsv.row(y);
        const std::uint8_t* prow = has_pier ? pier_mask.row(y) : nullptr;
        const int dy = y - kAvatarCy;
        for (int x = 16; x < kW - 16; ++x) {
            if ((x < 56 || x >= kW - 56) && y >= 96) continue;
            const int dx = x - kAvatarCx;
            if (dx * dx + dy * dy <= kAvatarR2) continue;
            if (prow != nullptr && prow[x] != 0) continue;
            ++valid;
            const int b = br[x * 3 + 0];
            const int g = br[x * 3 + 1];
            const int r = br[x * 3 + 2];
            const int h = hr[x * 3 + 0];
            const int s = hr[x * 3 + 1];
            const int v = hr[x * 3 + 2];
            const bool is_cool_shallow = (h >= 62 && b >= r + 6);
            const bool is_night_teal_turf =
                (h >= 70 && h <= 98 && s >= 75 && v >= 45 && v <= 150 && (g - r) >= 16 && (b - r) >= 16);
            const bool is_grass =
                (include_night_teal_turf && is_night_teal_turf) ||
                (!is_cool_shallow && h >= 34 && h <= 82 && s >= 65 && v >= 45 && g >= r + 8 && g >= b + 10);
            const bool is_snow =
                (v >= 198 && s <= 35 && r >= 175 && g >= 180 && b >= 190 && b >= r - 8 && b >= g - 8);
            if (is_grass || is_snow) {
                if (is_grass) ++grass_cnt;
                if (is_snow) ++snow_cnt;
                inland_sum_dx += static_cast<double>(dx) * kInvHalfW;
                inland_sum_dy += static_cast<double>(dy) * kInvHalfH;
            } else {
                ++open_cnt;
                open_sum_dx += static_cast<double>(dx) * kInvHalfW;
                open_sum_dy += static_cast<double>(dy) * kInvHalfH;
            }
        }
    }
    if (valid < 60) {
        return out;
    }
    const int inland_cnt = grass_cnt + snow_cnt;
    out.grass_ratio = static_cast<double>(grass_cnt) / static_cast<double>(valid);
    out.snow_ratio = static_cast<double>(snow_cnt) / static_cast<double>(valid);
    const double inland_ratio = static_cast<double>(inland_cnt) / static_cast<double>(valid);
    const double open_ratio = static_cast<double>(open_cnt) / static_cast<double>(valid);
    out.inland_dx = (inland_cnt > 0) ? (inland_sum_dx / static_cast<double>(inland_cnt)) : 0.0;
    out.inland_dy = (inland_cnt > 0) ? (inland_sum_dy / static_cast<double>(inland_cnt)) : 0.0;
    const double open_dx = (open_cnt > 0) ? (open_sum_dx / static_cast<double>(open_cnt)) : 0.0;
    const double open_dy = (open_cnt > 0) ? (open_sum_dy / static_cast<double>(open_cnt)) : 0.0;
    out.decision = petit::coastal::compute_inland_away_walk_angle(
        inland_ratio, out.inland_dx, out.inland_dy, open_ratio, open_dx, open_dy,
        fallback_angle_rad, last_known_side);
    return out;
}

HorizonCoastCandidate evaluate_horizon_coast_candidate(const ImageView& bgr_frame,
                                                       const CoastalSceneSegment& scene,
                                                       const CoordMapper* mapper) {
    (void)mapper;
    HorizonCoastCandidate out{};
    constexpr int kW = 320;
    constexpr int kH = 180;
    Image small;
    Image hsv;
    if (!prepare_small_bgr_hsv(bgr_frame, small, hsv)) {
        return out;
    }
    const bool has_onnx_ocean = scene.used_coastal_seg_onnx &&
                                !scene.ocean.mask_small.empty() &&
                                scene.ocean.mask_small.width() == kW &&
                                scene.ocean.mask_small.height() == kH;

    // 仅遮蔽顶栏左右真实 UI 图标（左上头像/延迟与右上 6 活动图标），保留顶部中央地平线远海窗口，
    // 解决 hud_valid 整条切掉 y<12% 导致草地纵深平视远海条带（实机 t0256s/t0306s y∈[4%,14%]）被裁光的问题。
    auto is_top_hud_icon = [](int x, int y) noexcept -> bool {
        return y < 29 && (x < 52 || x > 188);
    };

    auto classify_pixel = [&](int x, int y, bool& is_grass, bool& is_sand, bool& is_sea) noexcept {
        const std::uint8_t* br = small.row(y) + x * 3;
        const std::uint8_t* hr = hsv.row(y) + x * 3;
        const int b = br[0];
        const int g = br[1];
        const int r = br[2];
        const int h = hr[0];
        const int s = hr[1];
        const int v = hr[2];

        is_grass = (h >= 34 && h <= 82 && s >= 65 && v >= 45 && g >= r + 8 && g >= b + 10);
        const bool is_snow = (v >= 165 && s <= 55 && b >= r - 8 && b >= g - 8);
        is_sand = (!is_grass && !is_snow &&
                   r >= 135 && g >= 105 && (r - b) >= 20 && (g - b) >= 8 &&
                   h >= 8 && h <= 28 && s >= 28 && s <= 175 && v >= 135);

        // 双重天空色剔除：排除高亮度淡青白天空（实机 S≈32..50, V≈226..230）与浅天蓝误判。
        const bool pale_sky = (h >= 85 && h <= 125 && s <= 54 && v >= 220);
        const bool bright_sky = (h >= 92 && h <= 122 && s <= 115 && v >= 228);
        const bool hsv_sea = (!is_grass && !pale_sky && !bright_sky &&
                              h >= 86 && h <= 122 && s >= 58 && v >= 55 && v <= 228 &&
                              (b - r) >= 28 && (g - r) >= 10);
        // 优先复用 ONNX 远海语义，但过滤平视域外绿草/淡天假阳性（如实机内陆台地 t0288s/t0342s）。
        const bool onnx_sea = has_onnx_ocean &&
                              (scene.ocean.mask_small.row(y)[x] != 0) &&
                              !is_grass && !pale_sky && !bright_sky &&
                              (b >= r + 8 || g >= r + 8);
        is_sea = hsv_sea || onnx_sea;
    };

    int valid_cols = 0;
    int supported_cols = 0;
    int supported_sea_px = 0;
    int open_beach_cols = 0;
    double weighted_x = 0.0;
    double total_w = 0.0;
    double beach_weighted_x = 0.0;
    double beach_total_w = 0.0;

    for (int x = 8; x < kW - 8; ++x) {
        ++valid_cols;
        int sea_start = -1;
        int sea_end = -1;
        int cur_run = 0;
        int grass_above = 0;

        // 逐列自顶向下扫描 y ∈ [0%, 43%] 寻找最靠上的有效远海条带（严禁上方夹有厚绿草）。
        for (int y = 0; y < 78; ++y) {
            if (is_top_hud_icon(x, y)) continue;
            bool gr = false;
            bool sd = false;
            bool sea = false;
            classify_pixel(x, y, gr, sd, sea);
            if (sea) {
                if (cur_run == 0 && grass_above >= 4) {
                    continue;
                }
                ++cur_run;
                if (cur_run >= 2) {
                    if (sea_start < 0) sea_start = y - cur_run + 1;
                    sea_end = y;
                }
            } else {
                if (sea_end >= 0 && cur_run >= 2) {
                    break;
                }
                cur_run = 0;
                if (gr) ++grass_above;
            }
        }

        // 结构防天空红线：远海底边紧邻下方 1..8 行内必须衔接 >=6 行连续暖沙滩且中间无绿草阻隔，
        // 纯蓝天+绿草/纯蓝天+雪地/内陆草坡台地在此列校验中 100% 归零。
        if (sea_end >= 0) {
            const int sea_h = sea_end - sea_start + 1;
            int sand_below = 0;
            int first_sand_gap = -1;
            int grass_before_sand = 0;
            const int y_lim = std::min(125, sea_end + 40);
            for (int y = sea_end + 1; y < y_lim; ++y) {
                if (is_top_hud_icon(x, y)) continue;
                bool gr = false;
                bool sd = false;
                bool sea = false;
                classify_pixel(x, y, gr, sd, sea);
                if (sd) {
                    if (first_sand_gap < 0) first_sand_gap = y - sea_end;
                    ++sand_below;
                } else if (gr) {
                    if (first_sand_gap < 0) {
                        ++grass_before_sand;
                    } else if (sand_below >= 6) {
                        break;
                    }
                }
            }
            if (first_sand_gap >= 0 && first_sand_gap <= 8 && grass_before_sand <= 2 && sand_below >= 6) {
                ++supported_cols;
                supported_sea_px += sea_h;
                const double w = static_cast<double>(sea_h + std::min(sand_below, 20));
                weighted_x += static_cast<double>(x) * w;
                total_w += w;
            }
        }

        // 纯顶部开阔暖沙滩备选列（上方几乎无绿草且连续暖沙滩厚度 >=14 行，用于草地纵深仅见宽沙滩时的最低优先级兜底）。
        int top_grass = 0;
        int top_sand_run = 0;
        int top_sand_max = 0;
        for (int y = 0; y < 54; ++y) {
            if (is_top_hud_icon(x, y)) continue;
            bool gr = false;
            bool sd = false;
            bool sea = false;
            classify_pixel(x, y, gr, sd, sea);
            if (sd) {
                ++top_sand_run;
                if (top_sand_run > top_sand_max) top_sand_max = top_sand_run;
            } else {
                if (top_sand_max == 0 && gr) ++top_grass;
                top_sand_run = 0;
            }
        }
        if (top_grass <= 2 && top_sand_max >= 14) {
            ++open_beach_cols;
            beach_weighted_x += static_cast<double>(x) * static_cast<double>(top_sand_max);
            beach_total_w += static_cast<double>(top_sand_max);
        }
    }

    if (valid_cols > 0) {
        out.supported_ocean_cols = static_cast<double>(supported_cols) / static_cast<double>(valid_cols);
        out.open_beach_cols = static_cast<double>(open_beach_cols) / static_cast<double>(valid_cols);
    }
    out.horizon_ocean_ratio = static_cast<double>(supported_sea_px) / static_cast<double>(kW * kH);
    out.has_horizon_ocean = (out.supported_ocean_cols >= 0.14 && supported_sea_px >= 120);
    out.has_open_beach_band = (out.open_beach_cols >= 0.42);
    if (total_w > 1e-6) {
        out.ocean_center_x_norm = std::clamp((weighted_x / total_w) / static_cast<double>(kW), 0.0, 1.0);
    } else if (beach_total_w > 1e-6) {
        out.ocean_center_x_norm = std::clamp((beach_weighted_x / beach_total_w) / static_cast<double>(kW), 0.0, 1.0);
    }
    if (out.has_horizon_ocean) {
        out.score = std::clamp(0.45 * out.supported_ocean_cols + 12.0 * out.horizon_ocean_ratio, 0.0, 1.0);
    }
    return out;
}

} // namespace detail

namespace patrol_internal {

const BeachSegmenterAI* resolve_patrol_beach_seg(const TaskContext& ctx,
                                                 const CoastalSegmenterAI* seg_ai,
                                                 bool allow_onnx) noexcept {
    if (!allow_onnx || seg_ai == nullptr || ctx.coastal_ai == nullptr || !ctx.coastal_ai->beach_seg.ready()) {
        return nullptr;
    }
    return &ctx.coastal_ai->beach_seg;
}

double compute_raised_ocean_scan_ratio(const ImageView& bgr_frame,
                                       const ImageView& ocean_mask,
                                       double exclude_top_frac,
                                       const CoastalSceneSegment& scene) {
    if (ocean_mask.empty() || ocean_mask.channels() != 1) {
        return 0.0;
    }
    if (bgr_frame.empty() || bgr_frame.channels() < 3) {
        return compute_ocean_scan_ratio(bgr_frame, ocean_mask, exclude_top_frac, true);
    }
    const int ow = ocean_mask.width();
    const int oh = ocean_mask.height();
    const double frac = std::clamp(exclude_top_frac, 0.0, 0.95);
    const int y0 = std::clamp(static_cast<int>(std::lround(static_cast<double>(oh) * frac)), 0, oh - 1);
    const int total_px = ow * (oh - y0);
    if (total_px <= 0) {
        return 0.0;
    }

    const Image bgr24 = to_bgr24(bgr_frame);
    if (bgr24.empty()) {
        return compute_ocean_scan_ratio(bgr_frame, ocean_mask, exclude_top_frac, true);
    }
    const Image bgr_s = (bgr24.width() == ow && bgr24.height() == oh)
                            ? bgr24.clone()
                            : resize(bgr24.view(), ow, oh, InterpMode::Area);
    const Image hsv_s = bgr_to_hsv(bgr_s.view());

    // 草地仰天护栏：若脚下为大片绿草且无暖沙滩，且“海面”掩膜紧贴画面顶边并仅停留在上半屏，
    // 说明是抬头看到的高饱和纯蓝天空而非真实海面（真实草地望远海由 evaluate_horizon_coast_candidate 经暖沙滩结构校验接管）。
    const bool pure_grass_no_beach =
        (!scene.on_tidal_flat && scene.inland_grass_ratio >= 0.40 && scene.beach_sand_ratio < 0.08);
    if (pure_grass_no_beach) {
        int min_y = oh;
        int max_y = -1;
        for (int y = 0; y < oh; ++y) {
            const std::uint8_t* mr = ocean_mask.row(y);
            for (int x = 0; x < ow; ++x) {
                if (mr[x] != 0) {
                    if (y < min_y) min_y = y;
                    if (y > max_y) max_y = y;
                }
            }
        }
        if (max_y >= 0 && min_y <= (oh * 16) / 100 && max_y <= (oh * 48) / 100) {
            return 0.0;
        }
    }

    int valid_cnt = 0;
    for (int y = y0; y < oh; ++y) {
        const std::uint8_t* mr = ocean_mask.row(y);
        const std::uint8_t* br = bgr_s.row(y);
        const std::uint8_t* hr = hsv_s.row(y);
        for (int x = 0; x < ow; ++x) {
            if (mr[x] == 0) continue;
            const int b = br[x * 3 + 0];
            const int g = br[x * 3 + 1];
            const int r = br[x * 3 + 2];
            const int h = hr[x * 3 + 0];
            const int s = hr[x * 3 + 1];
            const int v = hr[x * 3 + 2];
            const bool sky_like = (h >= 92 && h <= 122 && s <= 115 && v >= 210);
            const bool grass_like = (h >= 34 && h <= 74 && s >= 65 && v >= 45 && g >= r + 8 && g >= b + 10);
            if (!sky_like && !grass_like) {
                ++valid_cnt;
            }
        }
    }
    return static_cast<double>(valid_cnt) / static_cast<double>(total_px);
}

// 原地 360° 扫海定位：
// - 真机实测极性：+dy 压向顶部全俯视，-dy 抬向天空；故抬头望远用负 dy、恢复俯视用正 dy。
// - 单步 step_dx = 220px 贴合 VirtualJoystick::drag_camera 单段限幅，移动触控零多余抬指。
// - 柔化 3 级渐进抬头（-90 -> -180 -> -270，看清海平线且绝不仰天看星空）+ 天空过滤 + 精确步数回退 + RAII 补压回俯视。
bool startup_onnx_coast_conflicts_with_land(const ImageView& frame,
                                             const CoastalSceneSegment& scene,
                                             const CoordMapper* mapper) {
    if (!scene.used_coastal_seg_onnx ||
        (scene.used_beach_seg_onnx && scene.beach_sand_ratio >= 0.28)) {
        return false;
    }
    const CoastalSceneSegment classic = segment_coastal_scene(
        frame, nullptr, mapper, /*allow_onnx=*/false, nullptr, /*force_beach_seg=*/false);
    return detail::has_classic_startup_inland_evidence(classic);
}

} // namespace patrol_internal

} // namespace petit
