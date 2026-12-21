#include "petit/tasks_v2.hpp"
#include "task_internal.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "petit/cast_calibration.hpp"
#include "petit/coastal/coastal_contour_tracker.hpp"
#include "petit/coastal/coastal_obstacle_avoidance.hpp"
#include "petit/coastal/large_dock_escape.hpp"
#include "petit/coastal_contour.hpp"
#include "petit/coastal/smooth_turn_servo.hpp"
#include "petit/fishing_funnel.hpp"
#include "petit/json_lite.hpp"
#include "petit/line_route.hpp"
#include "petit/nav/nav_session.hpp"
#include "petit/network_recovery.hpp"
#include "petit/pond.hpp"
#include "petit/route_metrics.hpp"
#include "petit/runtime_shot.hpp"
#include "petit/stamina_resupply.hpp"
#include "petit/task_recovery.hpp"
#include "petit/virtual_joystick.hpp"
#include "petit/water_vision.hpp"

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
    // 只否决强草地、低沙滩且经典路径完全没有近海依据的情况。单独缺水、
    // 缺 beach_seg 模型或暗光低置信度都不能否决海岸；未验证的雪地路径保持不变。
    return !classic_scene.used_coastal_seg_onnx &&
           classic_scene.inland_grass_ratio >= 0.55 &&
           classic_scene.beach_sand_ratio < 0.12 &&
           classic_scene.ocean.ocean_ratio < 0.015 &&
           classic_scene.raw_deep_ocean_ratio < 0.015 &&
           !classic_scene.on_tidal_flat && classic_scene.tidal_ratio < 0.05;
}

InlandNudgeBudget select_inland_nudge_budget_for_terrain(
    bool use_contour_2d,
    int quick_stall_streak,
    double ocean_ratio,
    double walk_time_s,
    double last_inland_nudge_walk_s,
    double ahead_corridor_water_ratio,
    std::optional<double> player_ocean_dist_px_720,
    bool on_tidal_flat,
    bool boulder_deadend_stall,
    double inland_grass_ratio,
    double cooldown_s = 20.0);

double compute_deep_bay_inland_carve_rad(OceanSide side,
                                         double eff_bearing_deg,
                                         double ahead_corridor_water_ratio);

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
double detect_front_star_grass_ratio(const ImageView& frame_bgr,
                                     const ImageView& ocean_mask,
                                     const ImageView& pier_mask,
                                     const ImageView& tidal_mask) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) {
        return 0.0;
    }
    constexpr int kW = 320;
    constexpr int kH = 180;
    const Image bgr24 = to_bgr24(frame_bgr);
    if (bgr24.empty()) {
        return 0.0;
    }
    const Image small = (bgr24.width() == kW && bgr24.height() == kH)
                            ? bgr24.clone()
                            : resize(bgr24.view(), kW, kH, InterpMode::Area);
    const Image hsv = bgr_to_hsv(small.view());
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

struct InlandEscapeFrameResult {
    petit::coastal::InlandEscapeDecision decision{};
    double grass_ratio = 0.0;
    double snow_ratio = 0.0;
    double inland_dx = 0.0;
    double inland_dy = 0.0;
};

// 全画面草地 + 雪地质心与开阔非草雪区质心计算（严格左右对称，供误入草地/雪地时自动向相反方向/海侧跑回海边）。
InlandEscapeFrameResult detect_inland_escape_vector(const ImageView& frame_bgr,
                                                    const ImageView& pier_mask,
                                                    double fallback_angle_rad = -VirtualJoystick::kPi * 0.5,
                                                    OceanSide last_known_side = OceanSide::None,
                                                    bool include_night_teal_turf = false) {
    InlandEscapeFrameResult out{};
    out.decision.walk_angle_rad = fallback_angle_rad;
    if (frame_bgr.empty() || frame_bgr.channels() < 3) {
        return out;
    }
    constexpr int kW = 320;
    constexpr int kH = 180;
    const Image bgr24 = to_bgr24(frame_bgr);
    if (bgr24.empty()) {
        return out;
    }
    const Image small = (bgr24.width() == kW && bgr24.height() == kH)
                            ? bgr24.clone()
                            : resize(bgr24.view(), kW, kH, InterpMode::Area);
    const Image hsv = bgr_to_hsv(small.view());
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
    if (bgr_frame.empty() || bgr_frame.channels() < 3) {
        return out;
    }

    constexpr int kW = 320;
    constexpr int kH = 180;
    const Image bgr24 = to_bgr24(bgr_frame);
    if (bgr24.empty()) {
        return out;
    }
    const Image small = (bgr24.width() == kW && bgr24.height() == kH)
                            ? bgr24.clone()
                            : resize(bgr24.view(), kW, kH, InterpMode::Area);
    const Image hsv = bgr_to_hsv(small.view());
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

// R20-A：急弯斜向高速推进时，旋转枢轴（角色脚底）真实地面总位移显著大于弧线投影；
// 仅在前方无巨石阻挡、严格正前向 (dy >= 20px) 且高置信脚底位移/速度达标时豁免假停滞（L/R 严格对称）。
bool is_oblique_foot_travel_progress(bool boulder_blocking_front,
                                     int inliers,
                                     double dx_1280,
                                     double dy_1280,
                                     double eff_dt) {
    if (boulder_blocking_front || inliers < 12 || dy_1280 < 20.0 || eff_dt <= 1e-6) {
        return false;
    }
    const double foot_travel = std::hypot(dx_1280, dy_1280);
    const double foot_speed = foot_travel / eff_dt;
    return foot_travel >= 90.0 && foot_speed >= 30.0;
}

// R20-B：低纹理平滑浅滩在误重按后可能 4.0s 内无 ORB 匹配；
// 仅在开阔浅滩 (tidal_ratio >= 0.35)、无巨石/无地标告警/无摇杆空圈/非陆地静止，
// 且重按后实测累计 >= 2 拍确认前向光流推进时才清除 post_reseat 熔断计时，其余场景 4.0s 底线零放松。
bool should_clear_post_reseat_on_tidal_flow(bool on_tidal_flat,
                                            double tidal_ratio,
                                            bool boulder_blocking_front,
                                            bool place_warned,
                                            bool joy_vis_idle,
                                            bool land_stationary,
                                            int post_reseat_fwd_count,
                                            double last_confirmed_fwd_progress_t,
                                            double place_reseat_wall_t) {
    return on_tidal_flat &&
           (tidal_ratio >= 0.35) &&
           !boulder_blocking_front &&
           !place_warned &&
           !joy_vis_idle &&
           !land_stationary &&
           (post_reseat_fwd_count >= 2) &&
           (place_reseat_wall_t > 0.0) &&
           (last_confirmed_fwd_progress_t > place_reseat_wall_t);
}

// R20-C：非码头浅滩凹湾轻绕的前走腿遇水安全停步 (GuardWalkStatus::Ocean) 时，
// 仅当 !avoid_pier、处于浅滩、海面占比 >= 0.10 且前方无巨石死角（L/R 对称）才视作成功绕弯；
// avoid_pier == true 的木码头绕桥路径 100% 保持原严审契约。
bool should_accept_tidal_bypass_ocean_turn(bool avoid_pier,
                                           const CoastalSceneSegment& sc,
                                           const Close3DBoulderHit& b3d,
                                           OceanSide side) {
    if (avoid_pier || !sc.on_tidal_flat || sc.ocean.ocean_ratio < 0.10) {
        return false;
    }
    const double inland_lane_walkable =
        (side == OceanSide::Left) ? b3d.right_walkable : b3d.left_walkable;
    const bool boulder_deadend =
        b3d.detected ||
        (b3d.area_px_720 >= 22000 && b3d.center_rock >= 0.20 && inland_lane_walkable < 0.18) ||
        (b3d.area_px_720 >= 28000 && b3d.left_walkable < 0.18 && b3d.right_walkable < 0.18 &&
         b3d.v_span >= 36.0);
    return !boulder_deadend;
}

// 02-01 + 09-H + 09-K：统一评估纯陆地帧间运动（严格要求 land_ok 有效陆地样本、有符号 sdy>=8.0 向下滚动、以及相位对齐后的 window_yaw_dx）。
struct PatrolGroundMotionEval {
    bool had_cam_yaw = false;
    double curved_prog_px = 0.0;
    bool genuine_fwd_scroll = false;
    bool curved_moving = false;
    bool confirmed_fwd_this_step = false;
    bool land_stationary = false;
    bool pure_horiz_yaw_stall = false;
};

PatrolGroundMotionEval evaluate_patrol_ground_motion(bool commanded_walk,
                                                     bool land_ok,
                                                     double land_mad,
                                                     double land_shift,
                                                     double mot,
                                                     double sdx,
                                                     double sdy,
                                                     double window_yaw_dx,
                                                     double deg_per_px) noexcept {
    PatrolGroundMotionEval ev{};
    ev.had_cam_yaw = (std::abs(window_yaw_dx) >= 10.0);
    if (mot >= 0.5 && std::abs(window_yaw_dx) >= 12.0) {
        ev.curved_prog_px = curved_forward_progress_px(sdx, sdy, window_yaw_dx * std::max(0.05, deg_per_px));
    }
    // 02-01: 必须使用有符号 sdy >= 8.0（前进时地面向下滚动为正），杜绝倒退/晃动负 sdy 冒充前向推进。
    ev.genuine_fwd_scroll = (sdy >= 8.0) && (!ev.had_cam_yaw || (sdy >= 0.25 * std::abs(sdx)));
    ev.curved_moving = (mot >= 0.5 && ev.genuine_fwd_scroll && ev.curved_prog_px >= 8.0);
    ev.confirmed_fwd_this_step =
        commanded_walk && (ev.curved_moving || (land_ok && land_mad >= 2.2 && ev.genuine_fwd_scroll));
    ev.land_stationary =
        commanded_walk && !ev.curved_moving && land_ok &&
        (land_mad < 1.85 || (land_shift < 4.0 && land_mad < 2.5));
    // 纯水平摆镜停滞：横向平移显著且纵向零滚动 (|sdy| < 8.0)，避免高速滚动周期混叠产生负 sdy 时被误判为水平摆镜停滞。
    ev.pure_horiz_yaw_stall = (std::abs(sdx) >= 8.0 && std::abs(sdy) < 8.0);
    return ev;
}

// 09-L：无裸指针依赖的单帧像素内容摘要（FNV-1a 64-bit 网格采样），彻底杜绝堆地址复用引发的旧帧缓存误命中。
std::uint64_t compute_frame_scene_cache_hash(const ImageView& rf) noexcept {
    if (rf.empty() || rf.width() <= 0 || rf.height() <= 0 || rf.channels() <= 0) {
        return 0u;
    }
    std::uint64_t h = 14695981039346656037ULL;
    auto mix = [&](std::uint64_t v) noexcept {
        h ^= v;
        h *= 1099511628211ULL;
    };
    const int w = rf.width();
    const int h_px = rf.height();
    const int ch = rf.channels();
    mix(static_cast<std::uint64_t>(w));
    mix(static_cast<std::uint64_t>(h_px));
    mix(static_cast<std::uint64_t>(ch));
    const int grid_x = 16;
    const int grid_y = 9;
    for (int gy = 0; gy < grid_y; ++gy) {
        const int y = std::clamp((gy * (h_px - 1)) / std::max(1, grid_y - 1), 0, h_px - 1);
        const std::uint8_t* row = rf.row(y);
        for (int gx = 0; gx < grid_x; ++gx) {
            const int x = std::clamp((gx * (w - 1)) / std::max(1, grid_x - 1), 0, w - 1);
            const std::uint8_t* p = row + static_cast<std::size_t>(x) * static_cast<std::size_t>(ch);
            std::uint64_t px = static_cast<std::uint64_t>(p[0]);
            if (ch >= 2) px |= (static_cast<std::uint64_t>(p[1]) << 8);
            if (ch >= 3) px |= (static_cast<std::uint64_t>(p[2]) << 16);
            mix(px);
        }
    }
    return h;
}

// 02-31：河钓两帧确认同鱼邻域距离配对（与海钓 160px@720p 口径一致），严防不同位置噪点累加误确认。
std::optional<FishShadow> update_river_fish_confirm_streak(int& streak,
                                                           std::optional<Point>& last_pt,
                                                           const std::vector<FishShadow>& fishes,
                                                           double scale,
                                                           double max_dist_720 = 160.0) {
    if (fishes.empty()) {
        streak = 0;
        last_pt.reset();
        return std::nullopt;
    }
    const double s = std::max(0.25, scale);
    const double max_dist = std::max(16.0, max_dist_720) * s;
    if (last_pt.has_value()) {
        const FishShadow* best = nullptr;
        double best_d = max_dist + 1.0;
        for (const auto& f : fishes) {
            const double d = std::hypot(static_cast<double>(f.cx - last_pt->x),
                                        static_cast<double>(f.cy - last_pt->y));
            if (d <= max_dist && d < best_d) {
                best_d = d;
                best = &f;
            }
        }
        if (best != nullptr) {
            ++streak;
            last_pt = Point{best->cx, best->cy};
            if (streak >= 2) {
                return *best;
            }
            return std::nullopt;
        }
    }
    streak = 1;
    last_pt = Point{fishes.front().cx, fishes.front().cy};
    return std::nullopt;
}

} // namespace detail

namespace {

// 仅在启用 ONNX 且 coastal_seg 与 beach_seg 均就绪时透传 beach_seg（开阔深海由快路零开销跳过）。
const BeachSegmenterAI* resolve_patrol_beach_seg(const TaskContext& ctx,
                                                 const CoastalSegmenterAI* seg_ai,
                                                 bool allow_onnx = true) noexcept {
    if (!allow_onnx || seg_ai == nullptr || ctx.coastal_ai == nullptr || !ctx.coastal_ai->beach_seg.ready()) {
        return nullptr;
    }
    return &ctx.coastal_ai->beach_seg;
}

// 与 VirtualJoystick::push 无障碍单指短步 swipe(260ms) 对齐。
constexpr double kAccessibilityPushDtS = 0.26;

enum class CastReelOutcome {
    Caught,
    Miss,
    Escaped,
    CastRejected,
    StaminaExhausted,
    Stopped,
    CaptureFailed,
};

struct PatrolSessionStats {
    std::string_view task;
    std::string_view mode;
    std::string_view session_id;
    double session_start_s = 0.0;
    int escaped = 0;
    int bite_timeouts = 0;
    int reel_timeouts = 0;

    int timeouts() const noexcept { return bite_timeouts + reel_timeouts; }
};

enum class GuardWalkStatus {
    Done,
    Ocean,
    OceanLost,
    Stalled,
    Pier,
    Stopped,
};

struct NavMotionTracker {
    nav::NavSession* nav = nullptr;
    Image prev_frame;
    double last_t = 0.0;
    bool was_moving = false;
    bool was_pulse = false;
    bool was_sprinting = false;
    double move_angle = -VirtualJoystick::kPi * 0.5;
    double move_mag = 0.0;
    double pending_cam_dx = 0.0;
    int recovery_stalls = 0;
    double recovery_cooldown_until = -1e9;
    std::int64_t override_rev = 0;
    bool prev_out_of_zone = false;

    void init(nav::NavSession& session, double start_t) {
        nav = &session;
        last_t = start_t;
        override_rev = session.active() ? session.overrides().revision : 0;
    }

    void flush_yaw() {
        if (nav && nav->active() && pending_cam_dx != 0.0) {
            nav::record_cam_drag_yaw(*nav, pending_cam_dx);
            pending_cam_dx = 0.0;
        }
    }

    void reset(double now_s) {
        flush_yaw();
        prev_frame = {};
        was_moving = false;
        was_pulse = false;
        last_t = now_s;
    }

    void begin_tick(const Image& cur_frame, double now_s, bool passive = false) {
        if (!nav || !nav->active()) return;
        if (was_moving) {
            // A repeated buffer supplies no evidence of movement. Integrating
            // joystick and yaw commands here would walk through a frozen scene.
            if (passive && !prev_frame.empty() &&
                prev_frame.width() == cur_frame.width() && prev_frame.height() == cur_frame.height() &&
                prev_frame.channels() == cur_frame.channels() &&
                std::equal(prev_frame.data(), prev_frame.data() + prev_frame.byte_size(), cur_frame.data())) {
                pending_cam_dx = 0;
                reset(now_s);
                return;
            }
            const double dt_s = was_pulse ? kAccessibilityPushDtS : std::clamp(now_s - last_t, 0.0, 2.0);
            if (dt_s > 0.0) {
                nav::MotionCommand cmd{};
                cmd.dt_s = dt_s;
                cmd.moving = true;
                cmd.sprinting = was_sprinting;
                cmd.move_rel_deg = nav::stick_angle_to_rel_deg(move_angle);
                cmd.move_magnitude = move_mag;
                cmd.camera_dx_px = pending_cam_dx;
                pending_cam_dx = 0.0;
                (void)nav->record_motion(prev_frame, cur_frame, cmd);
            } else {
                flush_yaw();
                nav->poll_overrides();
            }
            was_moving = false;
            was_pulse = false;
        } else {
            flush_yaw();
            nav->poll_overrides();
        }
        prev_frame = {};
        if (nav->overrides().revision != override_rev) {
            override_rev = nav->overrides().revision;
            recovery_cooldown_until = -1e9;
            recovery_stalls = 0;
        }
        last_t = now_s;
    }

    void end_tick(const VirtualJoystick& stick,
                  bool discrete_step,
                  bool commanded_walk,
                  double walk_angle,
                  double walk_mag,
                  Image&& cur_frame,
                  double now_s,
                  bool sprinting = false) {
        if (!nav || !nav->active()) return;
        const bool moving_now = stick.is_multitouch() ? stick.is_moving() : commanded_walk;
        if (discrete_step || !moving_now) {
            reset(now_s);
            return;
        }
        was_moving = true;
        was_sprinting = sprinting;
        was_pulse = !stick.is_multitouch();
        move_angle = stick.is_multitouch() ? stick.current_angle_rad() : walk_angle;
        move_mag = stick.is_multitouch() ? stick.current_magnitude() : walk_mag;
        prev_frame = std::move(cur_frame);
        last_t = now_s;
    }

    void flush_final(double now_s) {
        if (!nav || !nav->active()) return;
        if (was_moving) {
            const double dt_s = was_pulse ? kAccessibilityPushDtS : std::clamp(now_s - last_t, 0.0, 2.0);
            if (dt_s > 0.0) {
                const Image empty;
                nav::MotionCommand cmd{};
                cmd.dt_s = dt_s;
                cmd.moving = true;
                cmd.sprinting = was_sprinting;
                cmd.move_rel_deg = nav::stick_angle_to_rel_deg(move_angle);
                cmd.move_magnitude = move_mag;
                cmd.camera_dx_px = pending_cam_dx;
                pending_cam_dx = 0.0;
                (void)nav->record_motion(empty, empty, cmd);
            }
            was_moving = false;
            was_pulse = false;
        }
        flush_yaw();
        prev_frame = {};
    }
};

// 在背海陆地低纹理区估计 2D 视觉平移 (dx, dy)（粗搜 8px + 纵向 2px 精修 SAD，耗时 <0.06ms，零外部依赖）。
std::pair<double, double> estimate_inland_shift_720(const ImageView& prev_bgr,
                                                    const ImageView& cur_bgr,
                                                    OceanSide side) {
    if (prev_bgr.empty() || cur_bgr.empty() || prev_bgr.width() != cur_bgr.width() ||
        prev_bgr.height() != cur_bgr.height() || prev_bgr.channels() < 3 || cur_bgr.channels() < 3) {
        return {0.0, 0.0};
    }
    constexpr int kW = 160;
    constexpr int kH = 360; // 纵向 2px@720p 精修分辨率，避免 8px 粗网格在周期波纹半周期处向上/负向混叠
    const int src_w = prev_bgr.width();
    const int src_h = prev_bgr.height();
    auto sample_gray = [&](const ImageView& src, std::vector<std::uint8_t>& dst) {
        dst.resize(static_cast<std::size_t>(kW * kH));
        for (int y = 0; y < kH; ++y) {
            const int sy = std::clamp((y * src_h) / kH, 0, src_h - 1);
            const std::uint8_t* row = src.row(sy);
            for (int x = 0; x < kW; ++x) {
                const int sx = std::clamp((x * src_w) / kW, 0, src_w - 1);
                const std::uint8_t* p = row + sx * src.channels();
                dst[static_cast<std::size_t>(y * kW + x)] =
                    static_cast<std::uint8_t>((p[0] * 29 + p[1] * 150 + p[2] * 77) >> 8);
            }
        }
    };
    std::vector<std::uint8_t> gp, gc;
    sample_gray(prev_bgr, gp);
    sample_gray(cur_bgr, gc);

    const int x0 = (side == OceanSide::Left) ? 88 : 16;
    const int x1 = (side == OceanSide::Left) ? 144 : 72;
    const int y0 = 20 * 4;
    const int y1 = 70 * 4;
    constexpr int kR = 6;        // 横向 ±48px (1/8 尺度)
    constexpr int kMinDy = -24;  // 向上/后退 -48px (2px 尺度，y0+kMinDy=56>=0)
    // 02-01: 疾跑状态 0.4~1.1s 窗口真实向下前滚可达 +50~+128px，扩至 +64 (+128px@720p，y_max+64=336<360)，保持 L/R 严格对称。
    constexpr int kMaxDy = 64;

    // 固定无 HUD 采样域（向内收缩 kR=6 保护边距，且 L/R 严格按 x'=158-x 镜像对称），
    // 1) 防止静态左下摇杆/右下动作键的高对比度边缘在光滑低纹理沙滩上把块匹配死锁在 (0,0)；
    // 2) 保证所有 (dx, dy) 在完全相同的静态像素集合上求 SAD，杜绝采样域随偏移变化在纯竖条纹理上引入虚假纵向位移。
    auto is_hud_or_avatar_margin = [](int x, int y90) noexcept -> bool {
        if ((x <= 54 || x >= 104) && y90 >= 33) return true;
        if ((x <= 40 || x >= 118) && y90 <= 37) return true;
        if (x >= 68 && x <= 90 && y90 >= 30 && y90 <= 66) return true;
        return false;
    };
    std::vector<std::pair<int, int>> sample_pts;
    sample_pts.reserve(256);
    for (int y = y0; y < y1; y += 8) {
        const int y90 = y / 4;
        for (int x = x0; x < x1; x += 2) {
            if (!is_hud_or_avatar_margin(x, y90)) {
                sample_pts.emplace_back(x, y);
            }
        }
    }
    if (sample_pts.size() < 32u) {
        return {0.0, 0.0};
    }

    auto compute_sad = [&](int dx, int dy) -> double {
        double sad = 0.0;
        for (const auto& [x, y] : sample_pts) {
            sad += std::abs(static_cast<int>(gc[static_cast<std::size_t>((y + dy) * kW + (x + dx))]) -
                            static_cast<int>(gp[static_cast<std::size_t>(y * kW + x)]));
        }
        return sad;
    };
    auto dist2_720 = [](int dx, int dy) noexcept -> int {
        const int px = dx * 8;
        const int py = dy * 2;
        return px * px + py * py;
    };
    auto is_better = [&](double sad, int dx, int dy, double cur_sad, int cur_dx, int cur_dy) noexcept -> bool {
        if (sad < cur_sad) return true;
        if (sad > cur_sad) return false;
        const int d2 = dist2_720(dx, dy);
        const int cd2 = dist2_720(cur_dx, cur_dy);
        if (d2 != cd2) return d2 < cd2;
        return dy > cur_dy;
    };

    const double zero_sad = compute_sad(0, 0);
    double best_sad = zero_sad;
    int best_dx = 0;
    int best_dy = 0;

    // 阶段 1：横向 8px / 纵向 4px 网格分别记录正向 (dy>0) 与负向 (dy<0) 最优候选，再做 ±2px 精修。
    double coarse_pos_sad = 1e30;
    int coarse_pos_dx = 0;
    int coarse_pos_dy = 2;
    double coarse_neg_sad = 1e30;
    int coarse_neg_dx = 0;
    int coarse_neg_dy = -2;
    for (int dy = kMinDy; dy <= kMaxDy; dy += 2) {
        for (int dx = -kR; dx <= kR; ++dx) {
            if (dx == 0 && dy == 0) continue;
            const double sad = compute_sad(dx, dy);
            if (is_better(sad, dx, dy, best_sad, best_dx, best_dy)) {
                best_sad = sad;
                best_dx = dx;
                best_dy = dy;
            }
            if (dy > 0) {
                if (is_better(sad, dx, dy, coarse_pos_sad, coarse_pos_dx, coarse_pos_dy)) {
                    coarse_pos_sad = sad;
                    coarse_pos_dx = dx;
                    coarse_pos_dy = dy;
                }
            } else if (dy < 0) {
                if (is_better(sad, dx, dy, coarse_neg_sad, coarse_neg_dx, coarse_neg_dy)) {
                    coarse_neg_sad = sad;
                    coarse_neg_dx = dx;
                    coarse_neg_dy = dy;
                }
            }
        }
    }
    auto refine_vertical = [&](int cx, int cy) {
        const int lo = std::max(kMinDy, cy - 1);
        const int hi = std::min(kMaxDy, cy + 1);
        for (int dy = lo; dy <= hi; ++dy) {
            if (cx == 0 && dy == 0) continue;
            const double sad = compute_sad(cx, dy);
            if (is_better(sad, cx, dy, best_sad, best_dx, best_dy)) {
                best_sad = sad;
                best_dx = cx;
                best_dy = dy;
            }
        }
    };
    if (coarse_pos_sad < 1e29) {
        refine_vertical(coarse_pos_dx, coarse_pos_dy);
    }
    if (coarse_neg_sad < 1e29) {
        refine_vertical(coarse_neg_dx, coarse_neg_dy);
    }
    // 周期纹理（如浅滩波纹）跨越半波长时，正前向与负向别名的 SAD 等价且幅度接近，仅因最小距离偏置误选负向；
    // 仅在负向镜像半周期窗口 [|neg|-8px, |neg|+16px] 内存在与 best_sad 落差 <= zero_sad*2% 的等价正向解时择优前向，
    // 免疫 2 倍谐波干扰，且真实非周期后退与小步后退绝不翻转。
    if (best_dy < 0) {
        const int nyq_lo = std::max(1, -best_dy - 4);
        const int nyq_hi = std::min(kMaxDy, -best_dy + 8);
        double nyq_pos_sad = 1e30;
        int nyq_pos_dy = 0;
        for (int dy = nyq_lo; dy <= nyq_hi; ++dy) {
            const double sad = compute_sad(best_dx, dy);
            if (is_better(sad, best_dx, dy, nyq_pos_sad, best_dx, nyq_pos_dy)) {
                nyq_pos_sad = sad;
                nyq_pos_dy = dy;
            }
        }
        if (nyq_pos_dy > 0 && nyq_pos_sad <= best_sad + zero_sad * 0.02) {
            best_sad = nyq_pos_sad;
            best_dy = nyq_pos_dy;
        }
    }
    // 平坦/无纹理或纯整体亮暗闪动时，各偏移 SAD 基本一致，必须返回 (0,0) 而非首个角点 (-kR,-kR) 伪位移。
    if ((best_dx != 0 || best_dy != 0) && best_sad >= zero_sad * 0.94) {
        return {0.0, 0.0};
    }
    // 160x360 -> 1280x720 缩放倍率 (8.0, 2.0)。
    return {static_cast<double>(best_dx) * 8.0, static_cast<double>(best_dy) * 2.0};
}

} // namespace

namespace detail {

std::pair<double, double> estimate_inland_shift_720_for_test(const ImageView& prev_bgr,
                                                             const ImageView& cur_bgr,
                                                             OceanSide side) {
    return estimate_inland_shift_720(prev_bgr, cur_bgr, side);
}

} // namespace detail

namespace {

// 严格剔除海面掩膜、角色模型中心与左右镜像 HUD 按钮后的纯陆地帧间平均绝对差 (MAD)，
// 彻底免疫海浪翻滚伪运动与左右 HUD 面积差导致的非对称运动衰减。
double inland_ground_motion_mad(const ImageView& prev_bgr,
                                const ImageView& cur_bgr,
                                const ImageView& water_mask_small,
                                bool* out_valid = nullptr,
                                bool trim_top_quarter = false) {
    if (out_valid != nullptr) {
        *out_valid = false;
    }
    if (prev_bgr.empty() || cur_bgr.empty() || prev_bgr.width() != cur_bgr.width() ||
        prev_bgr.height() != cur_bgr.height() || prev_bgr.channels() < 3 || cur_bgr.channels() < 3) {
        return 10.0;
    }
    const int w = prev_bgr.width();
    const int h = prev_bgr.height();
    const int ch = prev_bgr.channels();
    const int mw = water_mask_small.width();
    const int mh = water_mask_small.height();
    std::vector<double> samples;
    samples.reserve(216);
    for (int gy = 0; gy < 12; ++gy) {
        const int pct_y = 20 + gy * 4; // y ∈ [20%, 64%] 避开顶栏与底部按钮
        const int y = std::clamp((h * pct_y) / 100, 0, h - 1);
        const std::uint8_t* ra = prev_bgr.row(y);
        const std::uint8_t* rb = cur_bgr.row(y);
        const int my = (mh > 0) ? std::clamp((y * mh) / std::max(1, h), 0, mh - 1) : -1;
        for (int gx = 0; gx < 18; ++gx) {
            const int pct_x = 16 + gx * 4; // x ∈ [16%, 84%] 严格左右对称采样
            // 左右镜像屏蔽四角 HUD 区（下角 x<=33% 或 x>=67% 且 y>=48%，上角 x<=27% 或 x>=73% 且 y<=34%）与角色躯干区
            if ((pct_x <= 33 || pct_x >= 67) && pct_y >= 48) continue;
            if ((pct_x <= 27 || pct_x >= 73) && pct_y <= 34) continue;
            if (pct_x >= 42 && pct_x <= 58 && pct_y >= 40 && pct_y <= 76) continue;

            const int x = std::clamp((w * pct_x) / 100, 0, w - 1);
            if (!water_mask_small.empty() && mw > 0 && my >= 0) {
                const int mx = std::clamp((x * mw) / std::max(1, w), 0, mw - 1);
                bool near_water = false;
                // 扩宽至 ±3px (320w ≈ ±12px@720p) 剔除拍岸浪花翻涌边缘，防止原地静止被浪花拉高陆地 MAD。
                for (int dy = -3; dy <= 3 && !near_water; ++dy) {
                    const std::uint8_t* wrow = water_mask_small.row(std::clamp(my + dy, 0, mh - 1));
                    for (int dx = -3; dx <= 3; ++dx) {
                        if (wrow[std::clamp(mx + dx, 0, mw - 1)] != 0) {
                            near_water = true;
                            break;
                        }
                    }
                }
                if (near_water) continue;
            }
            const std::size_t off = static_cast<std::size_t>(x) * static_cast<std::size_t>(ch);
            const double d = (std::abs(static_cast<int>(ra[off + 0]) - static_cast<int>(rb[off + 0])) +
                              std::abs(static_cast<int>(ra[off + 1]) - static_cast<int>(rb[off + 1])) +
                              std::abs(static_cast<int>(ra[off + 2]) - static_cast<int>(rb[off + 2]))) /
                             3.0;
            samples.push_back(d);
        }
    }
    if (samples.size() >= 12u) {
        if (out_valid != nullptr) {
            *out_valid = true;
        }
        // 绕桥强浪场景启用 75% 截尾均值剔除最高 25% 浪花/飞鸟离群尖峰；主巡航默认保留全样本均值以保持低纹理沙滩移动灵敏度。
        std::size_t keep = samples.size();
        if (trim_top_quarter) {
            std::sort(samples.begin(), samples.end());
            keep = std::max<std::size_t>(1u, (samples.size() * 3u) / 4u);
        }
        double sum_d = 0.0;
        for (std::size_t i = 0; i < keep; ++i) {
            sum_d += samples[i];
        }
        return sum_d / static_cast<double>(keep);
    }
    return 10.0;
}

// 绕障与归岸对称运动估计：当有效纯陆地采样点充足 (>=12) 时直接使用抗浪花截尾纯陆地 MAD，
// 严禁被未遮水面的 coastal_scene_motion 经 std::max 反向拉高导致原地站桩漏检；仅纯水面无陆地时回退 base_mot。
double symmetric_bypass_scene_motion(const ImageView& prev_bgr,
                                     const ImageView& cur_bgr,
                                     OceanSide side,
                                     const ImageView& water_mask_small = {}) {
    bool land_ok = false;
    const double land_mot =
        inland_ground_motion_mad(prev_bgr, cur_bgr, water_mask_small, &land_ok, /*trim_top_quarter=*/true);
    if (land_ok) {
        return land_mot;
    }
    return coastal_scene_motion(prev_bgr, cur_bgr, side);
}

void append_radiant_summary(PatrolFishingResult& res) {
    res.summary = format_harvest_summary(res.harvest_counts, res.total_catches);
    if (res.radiant_catches > 0) {
        if (!res.summary.empty()) res.summary += "｜";
        res.summary += "【焕彩】×" + std::to_string(res.radiant_catches);
    }
    if (res.footprints_claimed > 0) {
        if (!res.summary.empty()) res.summary += "｜";
        res.summary += "顺手领足迹 " + std::to_string(res.footprints_claimed) + " 项";
    }
}

bool has_no_stamina_toast(TaskContext& ctx, const ImageView& fv, bool allow_ocr = true) {
    if (ctx.food != nullptr) {
        const FoodStatus fst = ctx.food->inspect(fv, *ctx.mapper);
        if (fst.hunger_zero || fst.low_stamina_toast) {
            return true;
        }
    }
    if (allow_ocr && ctx.ocr != nullptr) {
        std::vector<std::string> texts;
        for (const auto& h : detail::ocr_roi(ctx, fv, ctx.mapper->roi("center_toast"))) {
            texts.push_back(h.text);
        }
        if (is_no_stamina_texts(texts)) return true;
    }
    return false;
}

CastReelOutcome run_one_bite_and_reel(TaskContext& ctx,
                                      const PatrolFishingConfig& cfg,
                                      IlluminantCache& illum_cache,
                                      PatrolFishingResult& out,
                                      double& last_call_check_t,
                                      Image* out_stamina_frame = nullptr,
                                      double deadline_s = 1e18,
                                      std::optional<Point> bobber_hint = std::nullopt,
                                      PatrolSessionStats* session_stats = nullptr,
                                      bool is_gold_shadow = false,
                                      bool strict_pond_result = false,
                                      bool already_bitten = false,
                                      bool allow_visual_toast_fallback = false,
                                      double max_post_wait_s = 1.20,
                                      bool fast_bite = false) {
    if (!ctx.bite || !ctx.frames || !ctx.clock || !ctx.mapper || !ctx.touch) {
        return CastReelOutcome::CaptureFailed;
    }
    const auto can_start_pond = [&] { return !ctx.should_stop() && ctx.clock->now_s() < deadline_s; };
    std::optional<TouchCommandScope> pond_guard;
    if (strict_pond_result) {
        pond_guard.emplace(*ctx.touch, can_start_pond);
    }
    constexpr int kSafetyRefineStride = 6;
    constexpr int kIdleCheckStrideAfterGrace = 6;
    constexpr double kFastBiteFullScanIntervalS = 0.20; // #1068：快速咬钩局部 ROI 模式下每 0.20s 回退一次全区扫描保底
    CastButtonWatcher btn_watcher;
    auto bite_timing = RouteMetrics::measure_active(ctx, RoutePhase::BiteWait);
    const double wait_start = ctx.clock->now_s();
    IKnockGate* knock_gate = cfg.use_knock_audio ? ctx.knock_gate : nullptr;
    bool knock_was_available = false;
    bool knock_failure_logged = false;
    bool knock_veto_logged = false;
    int knock_logged_count = 0;
    if (knock_gate != nullptr) {
        knock_gate->arm(wait_start);
        knock_was_available = knock_gate->available(wait_start);
    }
    double last_stamina_check_t = wait_start - 1.0;
    double last_stamina_ocr_t = wait_start;
    double last_friend_popup_t = wait_start;
    double last_full_bite_scan_t = wait_start - 1.0;
    double prev_frame_t = -1.0;
    int wait_frame_idx = 0;
    int fast_local_scans = 0;
    int fast_full_scans = 0;
    std::vector<double> frame_intervals_ms;
    std::vector<double> detect_costs_ms;
    frame_intervals_ms.reserve(256);
    detect_costs_ms.reserve(256);
    auto pct_ms = [](std::vector<double> vals, double q) -> int {
        if (vals.empty()) return 0;
        std::sort(vals.begin(), vals.end());
        const std::size_t idx = std::min(
            vals.size() - 1,
            static_cast<std::size_t>(std::floor(q * static_cast<double>(vals.size() - 1))));
        return static_cast<int>(std::lround(vals[idx]));
    };
    [[maybe_unused]] auto format_bite_perf = [&]() -> std::string {
        return " fast_bite=" + std::string(fast_bite ? "1" : "0") +
               " frames=" + std::to_string(wait_frame_idx) +
               " local=" + std::to_string(fast_local_scans) +
               " full=" + std::to_string(fast_full_scans) +
               " frame_p50_ms=" + std::to_string(pct_ms(frame_intervals_ms, 0.50)) +
               " frame_p95_ms=" + std::to_string(pct_ms(frame_intervals_ms, 0.95)) +
               " det_p50_ms=" + std::to_string(pct_ms(detect_costs_ms, 0.50)) +
               " det_p95_ms=" + std::to_string(pct_ms(detect_costs_ms, 0.95));
    };
    bool got_bite = already_bitten;
    bool got_early_dialogue = false;
    bool duration_expired = false;
    Image early_frame;
    Image calm_button_baseline;
    int idle_streak = 0;
    double effective_bite_timeout_s = cfg.bite_timeout_s;

    while (!got_bite && (ctx.clock->now_s() - wait_start) < effective_bite_timeout_s) {
        const double iter_start_s = ctx.clock->now_s();
        const double next_tick_s = iter_start_s + kWaitBiteFastPollS;
        if (ctx.should_stop()) {
            bite_timing.finish(RouteResult::Cancelled);
            return CastReelOutcome::Stopped;
        }
        if (iter_start_s >= deadline_s) {
            duration_expired = true;
            break;
        }
        auto cap = ctx.frames->capture();
        if (strict_pond_result && (!can_start_pond() || ctx.clock->now_s() - wait_start >= effective_bite_timeout_s)) {
            if (ctx.clock->now_s() >= deadline_s) duration_expired = true;
            break;
        }
        if (!cap.ok() || (strict_pond_result &&
                          (cap.value.empty() || cap.value.width() != ctx.mapper->frame_width() ||
                           cap.value.height() != ctx.mapper->frame_height()))) {
            out.ok = false;
            out.message = "等咬钩期间截屏失败";
            bite_timing.finish(RouteResult::Failed);
            return CastReelOutcome::CaptureFailed;
        }
        const ImageView fv = cap.value.view();
        const double now_t = ctx.clock->now_s();
        if (prev_frame_t >= 0.0 && now_t >= prev_frame_t) {
            frame_intervals_ms.push_back((now_t - prev_frame_t) * 1000.0);
        }
        prev_frame_t = now_t;
        bool knock_protects_visual = false;
        if (knock_gate != nullptr) {
            const bool avail = knock_gate->available(now_t);
            if (avail) {
                knock_was_available = true;
                const int k_cnt = knock_gate->knocks();
                const double k_silent = knock_gate->silent_seconds(now_t);
                if (k_cnt > knock_logged_count) {
                    knock_logged_count = k_cnt;
                    detail::emit_info(ctx, "检测到碰钩声（第 " + std::to_string(k_cnt) + " 次），继续等咬钩");
                }
                if (k_cnt > 0 && k_silent < kKnockSilenceSeconds) {
                    knock_protects_visual = true;
                    if (k_silent < 3.5) {
                        effective_bite_timeout_s = std::max(
                            effective_bite_timeout_s, std::min(16.0, cfg.bite_timeout_s + 4.5));
                    }
                } else if (k_silent >= kKnockSilenceSeconds) {
                    detail::emit_info(ctx, "连续 5.5 秒未闻碰钩声，判定未入鱼口提前收竿");
                    const Point cp = ctx.mapper->point("cast_button");
                    (void)ctx.touch->click(cp.x, cp.y);
                    ctx.clock->sleep_s(0.45);
                    bite_timing.finish(RouteResult::Failed);
                    return CastReelOutcome::Miss;
                }
            } else if (knock_was_available && !knock_failure_logged) {
                knock_failure_logged = true;
                detail::emit_info(ctx, "碰钩声监听在等待中失效，降级为纯视觉等咬钩");
            }
        }
        const int cur_frame_idx = wait_frame_idx++;
        const bool safety_refine = ((cur_frame_idx % kSafetyRefineStride) == 0);
        const CastButtonWatchResult btn = btn_watcher.step(fv, *ctx.mapper, now_t);
        if (calm_button_baseline.empty() && !btn.candidate && !btn.triggered && (now_t - wait_start) >= 0.15) {
            calm_button_baseline = cap.value.clone();
        }

        bool idle_checked = false;
        bool idle_now = false;
        auto check_idle_once = [&]() -> bool {
            if (!idle_checked) {
                idle_checked = true;
                idle_now = (ctx.hud_probe != nullptr && ctx.hud_probe->is_idle_hud(fv, *ctx.mapper));
            }
            return idle_now;
        };

        // 按钮小 ROI 极速黄波/金环优先：命中候选时仅按需核查 1 次 !is_idle_hud() 即刻提竿。
        const bool bite_by_ring = btn.triggered && !check_idle_once();
        bool bite_by_icon = false;
        if (!bite_by_ring && ctx.bite->ready()) {
            if (fast_bite && bobber_hint.has_value()) {
                // #1068：快速咬钩识别优先在浮漂 240x240 局部 ROI 匹配，每 0.20s 回退一次全区扫描保底。
                const double det_t0 = ctx.clock->now_s();
                const bool need_full = (now_t - last_full_bite_scan_t) >= kFastBiteFullScanIntervalS;
                const Rect local_roi = need_full
                                           ? Rect{}
                                           : BiteDetector::fast_bite_local_roi(
                                                 *bobber_hint, *ctx.mapper, fv.width(), fv.height());
                if (!need_full && !local_roi.empty()) {
                    bite_by_icon = ctx.bite->detect(fv, *ctx.mapper, nullptr, &local_roi).has_value();
                    ++fast_local_scans;
                } else {
                    bite_by_icon = ctx.bite->detect(fv, *ctx.mapper).has_value();
                    last_full_bite_scan_t = now_t;
                    ++fast_full_scans;
                }
                detect_costs_ms.push_back(std::max(0.0, (ctx.clock->now_s() - det_t0) * 1000.0));
            } else {
                const BiteGateResult gate =
                    BiteDetector::evaluate_bite_gate(fv, *ctx.mapper, bobber_hint, /*sample_cast_ring=*/false);
                if (gate.bobber_triggered || btn.candidate || safety_refine) {
                    const double det_t0 = ctx.clock->now_s();
                    bite_by_icon = ctx.bite->detect(fv, *ctx.mapper).has_value();
                    ++fast_full_scans;
                    detect_costs_ms.push_back(std::max(0.0, (ctx.clock->now_s() - det_t0) * 1000.0));
                }
            }
        }
        if (bite_by_ring || bite_by_icon) {
            if (bite_by_ring) {
                detail::emit_info(ctx, "由主按钮小 ROI 黄波极速命中咬钩");
            }
            got_bite = true;
            break;
        }
        if (ctx.dialogue) {
            if (const auto dhit = ctx.dialogue->detect(fv, *ctx.mapper);
                dhit.has_value() && dhit->kind != DialogueKind::Choice) {
                got_early_dialogue = true;
                early_frame = std::move(cap.value);
                break;
            }
        }
        // 热循环内仅跑 <0.5ms 的低体力颜色检测；严禁每 0.45s 跑 350~580ms 全区 OCR 导致等咬钩跌至 1 FPS 错过咬钩窗口。
        if ((now_t - last_stamina_check_t) >= 0.45) {
            last_stamina_check_t = now_t;
            const bool allow_fallback_ocr = (ctx.food == nullptr && (now_t - last_stamina_ocr_t) >= 2.5);
            if (allow_fallback_ocr) {
                last_stamina_ocr_t = now_t;
            }
            if (has_no_stamina_toast(ctx, fv, allow_fallback_ocr)) {
                if (out_stamina_frame) *out_stamina_frame = std::move(cap.value);
                bite_timing.finish(RouteResult::Failed);
                return CastReelOutcome::StaminaExhausted;
            }
        }
        (void)detail::dismiss_incoming_call_if_present(ctx, fv, last_call_check_t, 1.5);
        if (detail::dismiss_friend_summary_if_present(ctx, fv, last_friend_popup_t, 1.2)) {
            idle_streak = 0;
            continue;
        }
        if ((now_t - wait_start) >= 1.8) {
            if (idle_checked || idle_streak > 0 || (cur_frame_idx % kIdleCheckStrideAfterGrace) == 0) {
                if (check_idle_once()) {
                    if (++idle_streak >= 3) {
                        if (ctx.food != nullptr) {
                            const FoodStatus fst = ctx.food->inspect(fv, *ctx.mapper);
                            if (fst.hunger_zero || fst.low_stamina_toast) {
                                if (out_stamina_frame) *out_stamina_frame = std::move(cap.value);
                                bite_timing.finish(RouteResult::Failed);
                                return CastReelOutcome::StaminaExhausted;
                            }
                        }
                        if (ctx.ocr != nullptr) {
                            std::vector<std::string> texts;
                            for (const auto& h : detail::ocr_roi(ctx, fv, ctx.mapper->roi("center_toast"))) {
                                texts.push_back(h.text);
                            }
                            if (is_no_stamina_texts(texts)) {
                                if (out_stamina_frame) *out_stamina_frame = std::move(cap.value);
                                bite_timing.finish(RouteResult::Failed);
                                return CastReelOutcome::StaminaExhausted;
                            }
                            if (is_reject_cast_texts(texts)) {
                                detail::emit_info(ctx, "检测到游戏提示当前位置无法钓鱼/离水面近一点");
                                bite_timing.finish(RouteResult::Failed);
                                return CastReelOutcome::CastRejected;
                            }
                        }
                        if (knock_protects_visual) {
                            if (!knock_veto_logged) {
                                knock_veto_logged = true;
                                detail::emit_info(
                                    ctx, "已检测到碰钩声（" + std::to_string(knock_logged_count) +
                                             " 次），暂停视觉鱼影游走提前收竿，继续等咬钩");
                            }
                            idle_streak = 0;
                            continue;
                        }
                        bite_timing.finish(RouteResult::Failed);
                        return CastReelOutcome::Miss;
                    }
                } else {
                    idle_streak = 0;
                }
            }
        } else {
            idle_streak = 0;
        }
        detail::sleep_until_deadline(ctx.clock, next_tick_s);
    }
    bite_timing.finish(got_bite || got_early_dialogue ? RouteResult::Ok
                                                      : (ctx.should_stop() ? RouteResult::Cancelled : RouteResult::Timeout));
    if (strict_pond_result && !can_start_pond()) {
        // 鱼塘到达截止时间时若鱼线仍在水中（非空闲 HUD），在无外部停止时有界收竿防挂线 ([C-02])。
        if (!ctx.should_stop() && duration_expired && ctx.hud_probe) {
            pond_guard.reset();
            auto fin = ctx.frames->capture();
            if (fin.ok() && !fin.value.empty() && !ctx.hud_probe->is_idle_hud(fin.value.view(), *ctx.mapper)) {
                const Point cp = ctx.mapper->point("cast_button");
                if (ctx.touch->click(cp.x, cp.y)) ctx.clock->sleep_s(0.45);
            }
        }
        return CastReelOutcome::Stopped;
    }
    const double bite_wait_s = std::max(0.0, ctx.clock->now_s() - wait_start);
    [[maybe_unused]] const double bite_wait_ms = bite_wait_s * 1000.0;
    if (FishingFunnel* af = active_fishing_funnel()) {
        af->record_stage_s(FunnelStage::WaitBite, bite_wait_s);
    }

    ReelResult rr{};
    if (got_early_dialogue) {
        PETIT_DBG_LOG(ctx, "[TELEM][BITE] algo=" + std::string(active_fishing_algo()) +
                               " outcome=early_dialogue wait_ms=" +
                               std::to_string(static_cast<int>(std::lround(bite_wait_ms))) +
                               format_bite_perf());
        rr.outcome = ReelOutcome::NewCatch;
        rr.dialogue_frame = std::move(early_frame);
    } else if (got_bite) {
        detail::emit_info(ctx, "检测到咬钩！开始收线控线……");
        PETIT_DBG_LOG(ctx, "[TELEM][BITE] algo=" + std::string(active_fishing_algo()) +
                               " outcome=bite wait_ms=" +
                               std::to_string(static_cast<int>(std::lround(bite_wait_ms))) +
                               format_bite_perf());
        FixedFishingConfig fcfg{};
        fcfg.reel_timeout_s = strict_pond_result
                                  ? std::min(cfg.reel_timeout_s, std::max(0.0, deadline_s - ctx.clock->now_s()))
                                  : cfg.reel_timeout_s;
        fcfg.gentle_redline = cfg.gentle_redline;
        fcfg.ocr_catch_name = cfg.ocr_catch_name || strict_pond_result || cfg.radiant_screenshot.enabled;
        fcfg.radiant_screenshot = cfg.radiant_screenshot;
        fcfg.cast_strategy = cfg.cast_strategy;
        const double reel_t0 = ctx.clock->now_s();
        rr = run_reel_loop(ctx, fcfg, illum_cache, calm_button_baseline.view());
        if (FishingFunnel* af = active_fishing_funnel()) {
            af->record_stage_s(FunnelStage::Reel, std::max(0.0, ctx.clock->now_s() - reel_t0));
        }
        out.red_events += rr.red_events;
        if (strict_pond_result && !can_start_pond()) {
            return CastReelOutcome::Stopped;
        }
        if (rr.outcome != ReelOutcome::Caught && rr.outcome != ReelOutcome::NewCatch) {
            if (rr.outcome == ReelOutcome::Timeout) {
                ++out.reel_timeouts;
                if (session_stats != nullptr) {
                    ++session_stats->reel_timeouts;
                }
                detail::emit_warn(ctx, "收线拉鱼超时，鱼已脱钩（累计上鱼 " + std::to_string(out.total_catches) + " 条）");
                return CastReelOutcome::Escaped;
            }
            if (rr.outcome == ReelOutcome::CaptureFailed) {
                out.ok = false;
                out.message = "收线过程中截屏失败";
                return CastReelOutcome::CaptureFailed;
            }
            return CastReelOutcome::Stopped;
        }
    } else if (!strict_pond_result) {
        // 根治 [C-02]：100% 完整保留海岸/河钓/街市钓的到时安全收竿与等咬超时直接点按收竿，绝不跨模式调用鱼塘浮漂校验。
        if (duration_expired) {
            detail::emit_info(ctx, "等待咬钩期间达到巡海/自定义时长上限，收竿安全收尾");
            const Point cp = ctx.mapper->point("cast_button");
            (void)ctx.touch->click(cp.x, cp.y);
            ctx.clock->sleep_s(0.6);
            return CastReelOutcome::Stopped;
        }
        ++out.bite_timeouts;
        if (session_stats != nullptr) {
            ++session_stats->bite_timeouts;
        }
        PETIT_DBG_LOG(ctx, "[TELEM][BITE] algo=" + std::string(active_fishing_algo()) +
                               " outcome=timeout wait_ms=" +
                               std::to_string(static_cast<int>(std::lround(bite_wait_ms))) +
                               format_bite_perf());
        detail::emit_warn(ctx, "抛钩等咬超时（未亮黄圈），收竿继续巡逻");
        const Point cp = ctx.mapper->point("cast_button");
        (void)ctx.touch->click(cp.x, cp.y);
        ctx.clock->sleep_s(0.6);
        return CastReelOutcome::Miss;
    } else {
        // 仅鱼塘严格模式（strict_pond_result == true）：双帧复核非空闲 HUD 即执行有界收竿防挂线，
        // 避免在 (active_float || non_idle_hud) 等价逻辑下重复跑 2 次无收益的 inland_seg ONNX 推理。
        ++out.bite_timeouts;
        if (session_stats != nullptr) {
            ++session_stats->bite_timeouts;
        }
        PETIT_DBG_LOG(ctx, "[TELEM][BITE] algo=" + std::string(active_fishing_algo()) +
                               " outcome=timeout_pond wait_ms=" +
                               std::to_string(static_cast<int>(std::lround(bite_wait_ms))) +
                               format_bite_perf());
        bool non_idle_hud = false;
        if (ctx.hud_probe && can_start_pond() && ctx.clock->now_s() + 0.70 < deadline_s) {
            auto frame_ok = [&](const Image& f) {
                return can_start_pond() && !f.empty() && f.width() == ctx.mapper->frame_width() &&
                       f.height() == ctx.mapper->frame_height();
            };
            auto first = ctx.frames->capture();
            if (first.ok() && frame_ok(first.value)) {
                const bool first_non_idle = !ctx.hud_probe->is_idle_hud(first.value.view(), *ctx.mapper);
                if (first_non_idle) {
                    ctx.clock->sleep_s(0.07);
                    if (!can_start_pond()) return CastReelOutcome::Stopped;
                    auto second = ctx.frames->capture();
                    if (second.ok() && frame_ok(second.value)) {
                        non_idle_hud = !ctx.hud_probe->is_idle_hud(second.value.view(), *ctx.mapper);
                    }
                }
            }
        }
        if (!can_start_pond()) return CastReelOutcome::Stopped;
        if (non_idle_hud && ctx.clock->now_s() + 0.60 < deadline_s) {
            const Point cp = ctx.mapper->point("cast_button");
            if (ctx.touch->click(cp.x, cp.y)) ctx.clock->sleep_s(0.6);
            detail::emit_warn(ctx, "等咬超时且界面仍处于持线态，执行有界安全收竿");
        } else {
            detail::emit_warn(ctx, "等咬超时，当前已处于空闲界面，无需补点收竿");
        }
        return CastReelOutcome::Miss;
    }

    detail::SettleReelOptions sopts{};
    sopts.ocr_catch_name = cfg.ocr_catch_name;
    sopts.radiant_screenshot = cfg.radiant_screenshot.enabled;
    sopts.strict_pond_result = strict_pond_result;
    sopts.allow_visual_toast_fallback = allow_visual_toast_fallback;
    sopts.max_post_wait_s = max_post_wait_s;
    sopts.max_dialogue_dismiss_clicks = 6;
    sopts.dialogue_dismiss_sleep_s = 0.40;
    sopts.deadline_s = deadline_s;
    if (strict_pond_result) {
        sopts.can_continue = can_start_pond;
    }
    const detail::SettleReelResult settled = detail::settle_reel_outcome(ctx, rr, sopts);
    if (settled.outcome == detail::SettledReelOutcome::Stopped || (strict_pond_result && !can_start_pond())) {
        return CastReelOutcome::Stopped;
    }
    if (settled.outcome != detail::SettledReelOutcome::Caught) {
        ++out.escaped;
        if (session_stats != nullptr) {
            ++session_stats->escaped;
        }
        if (strict_pond_result) {
            detail::emit_warn(ctx, settled.confirmed_by_line_snap_ocr
                                       ? "鱼塘收线检测到断线/脱钩提示，不计入钓获条数"
                                       : "鱼塘未识别到可信的渔获提示，按断线/脱钩处理不计数也不关闭弹窗");
        } else {
            detail::emit_warn(ctx, settled.confirmed_by_line_snap_ocr
                                       ? "检测到断线/脱钩提示，不计入钓获条数"
                                       : "收竿未检测到有效渔获提示，按断线/脱钩处理不计入钓获条数");
        }
        return CastReelOutcome::Escaped;
    }

    ++out.total_catches;
    if (settled.is_new_catch) {
        ++out.new_catches;
    }
    const std::optional<std::string> recorded_name = cfg.ocr_catch_name ? settled.fish_name : std::nullopt;
    if (recorded_name.has_value()) {
        out.harvest_counts[*recorded_name] += 1;
    }
    if (settled.is_radiant) {
        ++out.radiant_catches;
        if (cfg.radiant_screenshot.enabled) {
            const ImageView primary_shot =
                ((settled.is_new_catch || settled.is_radiant) && !rr.dialogue_frame.empty())
                    ? rr.dialogue_frame.view()
                    : (!settled.radiant_live_frame.empty()
                           ? settled.radiant_live_frame.view()
                           : (!rr.best_toast_full_frame.empty() ? rr.best_toast_full_frame.view()
                                                                : rr.end_frame.view()));
            const ImageView fallback_shot =
                !rr.end_frame.empty() ? rr.end_frame.view() : rr.dialogue_frame.view();
            const std::string_view mode_tag =
                (session_stats != nullptr && !session_stats->mode.empty())
                    ? std::string_view(session_stats->mode)
                    : (strict_pond_result ? std::string_view("pond") : std::string_view("patrol"));
            (void)save_radiant_catch_screenshot(
                ctx, cfg.radiant_screenshot, primary_shot, fallback_shot,
                recorded_name.value_or(""), mode_tag);
        }
    }
    const std::string display_name =
        recorded_name.has_value()
            ? *recorded_name
            : std::string(cfg.ocr_catch_name ? "已上鱼（待图鉴识别）" : "已上鱼（未开启鱼名识别）");
    detail::emit_ok(ctx, "巡逻上鱼：" + display_name +
                             (settled.is_radiant ? "【焕彩】" : "") +
                             (settled.is_new_catch ? "（新图鉴！）" : "") +
                             "｜累计上鱼 " + std::to_string(out.total_catches) +
                             " / 抛竿 " + std::to_string(out.casts_attempted) +
                             " / 鱼影 " + std::to_string(out.fish_sighted) +
                             " / 红线 " + std::to_string(out.red_events));
    if (session_stats != nullptr) {
        detail::FishCatchMetric cm{};
        cm.task = session_stats->task;
        cm.mode = session_stats->mode;
        cm.session_id = session_stats->session_id;
        cm.fish_name = recorded_name.value_or("");
        cm.is_radiant = settled.is_radiant;
        cm.is_new = settled.is_new_catch;
        cm.is_gold_shadow = is_gold_shadow;
        cm.casts = out.casts_attempted;
        cm.catches = out.total_catches;
        cm.red_events = out.red_events;
        cm.eats = out.eat_attempts;
        cm.escaped = session_stats->escaped;
        cm.bite_timeouts = session_stats->bite_timeouts;
        cm.reel_timeouts = session_stats->reel_timeouts;
        cm.timeouts = session_stats->timeouts();
        cm.duration_s = ctx.clock ? std::max(0.0, ctx.clock->now_s() - session_stats->session_start_s) : 0.0;
        detail::emit_fish_catch(ctx, cm);
        if (settled.is_radiant) {
            detail::emit_radiant_catch_alert(
                ctx, session_stats->task, session_stats->mode,
                recorded_name.value_or(""), out.casts_attempted);
        }
    } else if (settled.is_radiant) {
        const std::string_view mode_tag =
            strict_pond_result ? std::string_view("pond") : std::string_view("coastal");
        const std::string_view task_tag =
            strict_pond_result ? std::string_view("PetitInlandLakeFishing") : std::string_view("coastal_fishing");
        detail::emit_radiant_catch_alert(
            ctx, task_tag, mode_tag, recorded_name.value_or(""), out.casts_attempted);
    }
    return CastReelOutcome::Caught;
}

bool ensure_stamina_ok(TaskContext& ctx,
                       VirtualJoystick& stick,
                       const ImageView& fv,
                       bool auto_eat,
                       int& eat_attempts,
                       bool* out_ate = nullptr) {
    if (out_ate != nullptr) *out_ate = false;
    if (!ctx.food) return true;
    const FoodStatus st = ctx.food->inspect(fv, *ctx.mapper);
    if (!st.hunger_zero && !st.low_stamina_toast) return true;
    if (!auto_eat) return false;
    stick.release_camera();
    stick.release_move();
    // 空手巡海/未持竿态下 is_idle_hud 会返回 false 导致预检阻塞，补食前先确保装备鱼竿。
    if (ctx.hud_probe != nullptr && !ctx.hud_probe->is_rod_equipped(fv, *ctx.mapper)) {
        detail::ensure_rod_equipped(ctx, fv);
    }
    AutoEatConfig ecfg{};
    ecfg.defer_when_slot_hidden = false;
    bool force_eat = st.low_stamina_toast && !st.hunger_zero;
    bool pre_blocked = false;
    AutoEatResult er = run_safe_eat_guarded(ctx, ecfg, force_eat, 2.6, 0.12, &pre_blocked);
    eat_attempts += er.attempts;
    if ((pre_blocked || (er.outcome == EatOutcome::CircuitBroken && !er.food_bag_circuit_broken)) &&
        !ctx.should_stop() && ctx.frames != nullptr) {
        if (auto retry_cap = ctx.frames->capture(); retry_cap.ok() && !retry_cap.value.empty()) {
            const ImageView retry_fv = retry_cap.value.view();
            // 先尝试清理误开背包/面板/意外弹窗，避免在背包界面上盲点工具轮盘切鱼竿。
            const auto rec =
                recover_from_accidental_dialogue(ctx, &stick, 6.0, /*relock_pitch_after=*/false, &retry_fv);
            if (rec.recovered) {
                pre_blocked = false;
                er = run_safe_eat_guarded(ctx, ecfg, force_eat, 2.6, 0.12, &pre_blocked);
                eat_attempts += er.attempts;
            } else if (pre_blocked && ctx.hud_probe != nullptr &&
                       !ctx.hud_probe->is_rod_equipped(retry_fv, *ctx.mapper)) {
                detail::ensure_rod_equipped(ctx, retry_fv);
                pre_blocked = false;
                er = run_safe_eat_guarded(ctx, ecfg, force_eat, 2.6, 0.12, &pre_blocked);
                eat_attempts += er.attempts;
            }
        }
    }
    if (!pre_blocked && er.outcome == EatOutcome::NotNeeded && !force_eat && !ctx.should_stop()) {
        // 已确认低体力但吐司在等待 HUD 期间淡出，补试一次强制进食防止静默跳过。
        force_eat = true;
        pre_blocked = false;
        er = run_safe_eat_guarded(ctx, ecfg, /*force_attempt=*/true, 2.6, 0.12, &pre_blocked);
        eat_attempts += er.attempts;
    }
    if (pre_blocked) {
        // 已确认低体力/空体力前提下严禁将前置阻塞静默当作已恢复放行。
        detail::emit_shot(ctx, "stuck", "eat_blocked", "eat_blocked");
        detail::emit_warn(ctx, "检测到体力不足但补食前主界面持续受阻，拒绝静默放行");
        return false;
    }
    const bool restored = (er.outcome == EatOutcome::AteRestored ||
                           er.outcome == EatOutcome::OvereatDismissed);
    if (!restored && er.outcome == EatOutcome::NotNeeded) {
        detail::emit_warn(ctx, "检测到体力不足但补食返回无需进食，拒绝静默放行");
    }
    if (out_ate != nullptr && er.outcome == EatOutcome::AteRestored) *out_ate = true;
    return restored;
}

bool check_bag_full(TaskContext& ctx, const ImageView& fv) {
    std::vector<std::string> texts;
    for (const auto& h : detail::ocr_roi(ctx, fv, ctx.mapper->roi("center_toast"))) {
        texts.push_back(h.text);
    }
    return is_bag_full_texts(texts);
}

// #53 瞄准/抛竿/等咬中体力耗尽时：收竿 -> 安全补食 -> 原地 3 帧 @150ms 重锁 145px 内同品质鱼影并补抛一次。
enum class FishAttemptResult {
    Caught,
    Missed,
    OutOfRange,
    CastRejected,
    CompetitorAborted,
    StaminaStop,
    Aborted,
};

// 闭环屏幕转向居中对准鱼影：手机端长按抛竿圈仅在角色面朝方向 ±85px 内可调，且 drag_camera 只转视角不转角色。
// 先按真实方位角 atan2(dx, dy_up) 闭环转屏把鱼影拉到画面水平正中正前方（|dx|<=60px, dy_up>=40px），
// 再向正前方轻推摇杆 0.11s 对齐角色朝向，确保抛竿圈出生点紧邻鱼影中心；累计转角记入 out_total_cam_dx 供钓后回正。
void center_camera_on_fish(TaskContext& ctx,
                           VirtualJoystick& stick,
                           FishShadow& target,
                           const std::function<std::vector<FishShadow>(const ImageView&)>& detect_fn,
                           double& out_total_cam_dx,
                           double max_total_cam_dx = 520.0,
                           int max_iters = 2,
                           CastStrategy cast_strategy = CastStrategy::V034Classic,
                           std::optional<double> calibrated_deg_per_px = std::nullopt,
                           double* out_body_heading_screen_deg = nullptr) {
    if (!ctx.mapper || !ctx.clock || ctx.should_stop()) return;
    // 防呆释放巡海常驻镜头手指，确保随后转屏或抛竿不与 contact 1 并发冲突。
    if (stick.is_camera_held()) {
        stick.release_camera(TouchReleaseReason::Interact);
    }
    auto turn_timing = RouteMetrics::measure_active(ctx, RoutePhase::CameraTurn);
    const CastStrategyProfile prof = resolve_cast_strategy_profile(cast_strategy);
    const double s = std::max(0.25, ctx.mapper->scale());
    const Rect safe = ctx.mapper->safe_rect();
    const double center_x = static_cast<double>(safe.x) + static_cast<double>(safe.w) * 0.5;
    const double player_y = static_cast<double>(safe.y) + 420.0 * s;
    // 统一消费在线标定灵敏度（会话标定 > 实例/全域在线标定 > DPI 补偿默认斜率），消除策略表内硬编码漂移。
    const bool has_online = calibrated_deg_per_px.has_value() ||
                            stick.calibrated_deg_per_camera_px720().has_value() ||
                            global_calibrated_deg_per_camera_px720().has_value();
    const CastCameraSensitivity cam_sens =
        make_cast_camera_sensitivity(stick.effective_deg_per_camera_px720(calibrated_deg_per_px), has_online);
    const double kPxPerDeg = cam_sens.px_per_deg;
    const double kDegPerPx = cam_sens.deg_per_px;
    constexpr double kRadToDeg = 180.0 / VirtualJoystick::kPi;
    constexpr double kDegToRad = VirtualJoystick::kPi / 180.0;

    bool rotated_any = false;
    const double align_t0 = ctx.clock->now_s();
    [[maybe_unused]] int align_iters = 0;
    const double init_dx_720 = (static_cast<double>(target.cx) - center_x) / s;
    const double init_dy_up_720 = (player_y - static_cast<double>(target.cy)) / s;
    const double kCenterTolPx = prof.cam_center_tol_px;
    const double kMinDyUp = prof.cam_min_dy_up;
    const bool need_face_align = (std::abs(init_dx_720) > prof.cam_face_align_dx || init_dy_up_720 < kMinDyUp);

    for (int iter = 0; iter < max_iters && !ctx.should_stop(); ++iter) {
        const double dx_720 = (static_cast<double>(target.cx) - center_x) / s;
        const double dy_up_720 = (player_y - static_cast<double>(target.cy)) / s;
        if (std::abs(dx_720) <= kCenterTolPx && dy_up_720 >= kMinDyUp) {
            break;
        }
        ++align_iters;
        const double bearing_deg = std::atan2(dx_720, dy_up_720) * kRadToDeg;
        double step_dx = std::clamp(bearing_deg * kPxPerDeg, -prof.cam_max_step_dx, prof.cam_max_step_dx);
        const double remain_pos = max_total_cam_dx - out_total_cam_dx;
        const double remain_neg = -max_total_cam_dx - out_total_cam_dx;
        step_dx = std::clamp(step_dx, remain_neg, remain_pos);
        if (std::abs(step_dx) < prof.cam_min_step_dx) {
            break;
        }
        if (iter == 0) {
            detail::emit_info(ctx, "转屏对准鱼影中心（方位角 " +
                                       std::to_string(static_cast<int>(std::lround(bearing_deg))) +
                                       "°，drag_dx=" + std::to_string(static_cast<int>(std::lround(step_dx))) + "）");
        }
        const int drag_steps = prof.fast_damped_first_jump ? 4 : 5;
        const double drag_step_s = prof.fast_damped_first_jump ? 0.014 : 0.018;
        (void)stick.drag_camera(step_dx, 0.0, drag_steps, drag_step_s, /*resume_move=*/false);
        out_total_cam_dx += step_dx;
        rotated_any = true;
        ctx.clock->sleep_s(prof.cam_step_sleep_s);

        // P0 必保修复：按正号旋转角 +step_dx * kDegPerPx * kDegToRad 在抓帧前投影预期鱼位，避免大转角匹配错鱼影。
        const double rot_rad = step_dx * kDegPerPx * kDegToRad;
        const double cr = std::cos(rot_rad);
        const double sr = std::sin(rot_rad);
        const double pred_x = center_x + (dx_720 * cr - dy_up_720 * sr) * s;
        const double pred_y = player_y - (dx_720 * sr + dy_up_720 * cr) * s;
        target.cx = std::clamp(static_cast<int>(std::lround(pred_x)), safe.x + 8, safe.right() - 8);
        target.cy = std::clamp(static_cast<int>(std::lround(pred_y)), safe.y + 8, safe.bottom() - 8);

        if (!detect_fn || !ctx.frames || ctx.should_stop()) break;
        auto cap = ctx.frames->capture();
        if (!cap.ok() || cap.value.empty()) break;
        const auto fresh = detect_fn(cap.value.view());
        if (fresh.empty()) break;

        // 按旋转后的预测坐标优先匹配原鱼影，未命中则选最靠近屏幕正中前方的鱼影。
        const FishShadow* best_f = nullptr;
        double best_score = 1e18;
        for (const auto& f : fresh) {
            const double d_pred = std::hypot(static_cast<double>(f.cx) - pred_x, static_cast<double>(f.cy) - pred_y);
            const double d_mid = std::hypot(static_cast<double>(f.cx) - center_x,
                                            static_cast<double>(f.cy) - (safe.y + 260.0 * s));
            double sc = (d_pred <= 260.0 * s) ? d_pred : (300.0 * s + d_mid);
            if (f.is_gold != target.is_gold) sc += 200.0 * s;
            if (sc < best_score) {
                best_score = sc;
                best_f = &f;
            }
        }
        if (best_f == nullptr) break;
        const double new_dx_720 = (static_cast<double>(best_f->cx) - center_x) / s;
        const double new_dy_up_720 = (player_y - static_cast<double>(best_f->cy)) / s;
        const double prev_abs_bearing = std::abs(bearing_deg);
        const double new_abs_bearing = std::abs(std::atan2(new_dx_720, new_dy_up_720) * kRadToDeg);
        target = *best_f;
        // 画面未随转屏变化（例如静态合成帧或镜头受限）时立即退出，避免空转。
        if ((prev_abs_bearing - new_abs_bearing) < 6.0 && (std::abs(dx_720) - std::abs(new_dx_720)) < 15.0) {
            break;
        }
    }

    // 转屏居中后按策略推左摇杆让角色正面朝向鱼影（v034_classic 轻推防吓鱼，mobile_refined 钳制正前 ±38° 扇区）。
    if ((rotated_any || need_face_align) && !ctx.should_stop()) {
        double face_angle = 0.0;
        double step_dur = prof.face_step_dur_s;
        if (prof.clamp_face_sector) {
            const double raw_dx = static_cast<double>(target.cx) - center_x;
            const double raw_dy_up = std::max(32.0 * s, player_y - static_cast<double>(target.cy));
            const double clamped_off_rad = std::clamp(std::atan2(raw_dx, raw_dy_up), -0.66, 0.66);
            face_angle = -VirtualJoystick::kPi * 0.5 + clamped_off_rad;
            const double cur_dy_up_720 = (player_y - static_cast<double>(target.cy)) / s;
            const bool big_turn_safe = (std::abs(out_total_cam_dx) >= 85.0 && cur_dy_up_720 >= 75.0);
            step_dur = big_turn_safe ? prof.face_step_big_turn_dur_s : prof.face_step_dur_s;
        } else {
            face_angle = std::atan2(static_cast<double>(target.cy) - player_y,
                                    static_cast<double>(target.cx) - center_x);
        }
        (void)stick.step_move(face_angle, prof.face_step_mag, step_dur, /*release_after=*/true);
        if (out_body_heading_screen_deg != nullptr) {
            *out_body_heading_screen_deg =
                (face_angle + VirtualJoystick::kPi * 0.5) * kRadToDeg;
        }
        ctx.clock->sleep_s(prof.face_settle_s);
        // 0.3.7 极速精准在转镜后已执行一次鲜帧检测，原地微转向（75~95ms）位移极小且紧接着瞄准首帧即会重新检测，
        // 跳过此处冗余全帧 ONNX 推理可直省 250~450ms [ALIGN] 定位延迟。
        const bool skip_post_face_detect = (prof.fast_damped_first_jump && rotated_any);
        if (!skip_post_face_detect && detect_fn && ctx.frames && !ctx.should_stop()) {
            if (auto fc = ctx.frames->capture(); fc.ok() && !fc.value.empty()) {
                const auto fresh = detect_fn(fc.value.view());
                if (!fresh.empty()) {
                    const FishShadow* best_f = nullptr;
                    double best_d = 1e18;
                    for (const auto& f : fresh) {
                        const double d = std::hypot(static_cast<double>(f.cx - target.cx),
                                                    static_cast<double>(f.cy - target.cy));
                        if (d < best_d) {
                            best_d = d;
                            best_f = &f;
                        }
                    }
                    if (best_f != nullptr && best_d <= 220.0 * s) {
                        target = *best_f;
                    }
                }
            }
        }
    }
    const double align_s = std::max(0.0, ctx.clock->now_s() - align_t0);
    if (FishingFunnel* af = active_fishing_funnel()) {
        af->record_stage_s(FunnelStage::AlignApproach, align_s);
    }
    PETIT_DBG_LOG(ctx, "[TELEM][ALIGN] algo=" + std::string(active_fishing_algo()) +
                           " ms=" + std::to_string(static_cast<int>(std::lround(align_s * 1000.0))) +
                           " iters=" + std::to_string(align_iters) +
                           " init_dx=" + std::to_string(static_cast<int>(std::lround(init_dx_720))) +
                           " init_dy_up=" + std::to_string(static_cast<int>(std::lround(init_dy_up_720))) +
                           " cam_dx=" + std::to_string(static_cast<int>(std::lround(out_total_cam_dx))) +
                           " final=(" + std::to_string(target.cx) + "," + std::to_string(target.cy) + ")");
}

// 估算俯视角下角色站位 (center_x, safe.y + 420*s) 到鱼身中心的 720p 平面距离。
double estimate_topdown_fish_dist_720(const CoordMapper& mapper, Point fish_xy) {
    const double s = std::max(0.25, mapper.scale());
    const Rect safe = mapper.safe_rect();
    const double center_x = static_cast<double>(safe.x) + static_cast<double>(safe.w) * 0.5;
    const double player_y = static_cast<double>(safe.y) + 420.0 * s;
    const double dx_720 = (static_cast<double>(fish_xy.x) - center_x) / s;
    const double dy_720 = (static_cast<double>(fish_xy.y) - player_y) / s;
    return std::hypot(dx_720, dy_720);
}

struct ApproachFishResult {
    bool reacquired = true;     // 结束时是否仍锁定鱼影（或未追丢）
    bool hit_waterline = false; // 是否已真正抵近水岸边缘无法继续靠前
    bool stalled = false;       // 是否因陆地实际位移过小/无法继续拉近而提前收手
    int steps_taken = 0;
    int lost_steps = 0;
    double final_dist_720 = 0.0;
};

// 俯视角估距与精简持续追鱼靠岸：手机端抛竿圈舒适覆盖至 ~185px(720p)。
// 仅在 >185px 时靠岸走近至 ~150px（最多 4 步）；途中鱼影暂隐继续沿原鱼影方向跟进（最多 2 步 + 复检微扫）；
// 通过去水陆地帧差 + 最小实测距差 (>=15px) 及时识破微小/无效移动，避免反复贴岸白跑。
ApproachFishResult approach_fish_in_topdown_view(
    TaskContext& ctx,
    VirtualJoystick& stick,
    FishShadow& target,
    const std::function<std::vector<FishShadow>(const ImageView&)>& detect_fn,
    const std::function<Image(const ImageView&)>& water_mask_fn = {},
    double trigger_dist_720 = 195.0,
    double ideal_dist_720 = 160.0,
    int max_steps = 3,
    double* io_cam_dx = nullptr) {
    ApproachFishResult out{};
    if (!ctx.mapper || !ctx.clock || !ctx.frames || !detect_fn || ctx.should_stop()) return out;
    auto nav_timing = RouteMetrics::measure_active(ctx, RoutePhase::Navigation);
    const double s = std::max(0.25, ctx.mapper->scale());
    const Rect safe = ctx.mapper->safe_rect();
    const double center_x = static_cast<double>(safe.x) + static_cast<double>(safe.w) * 0.5;
    const double player_y = static_cast<double>(safe.y) + 420.0 * s;
    out.final_dist_720 = estimate_topdown_fish_dist_720(*ctx.mapper, {target.cx, target.cy});

    auto erode_mask_3x3 = [](const ImageView& src) -> Image {
        if (src.empty() || src.width() < 3 || src.height() < 3) return Image::from_view(src);
        const int mw = src.width();
        const int mh = src.height();
        Image dst(mw, mh, 1, 0);
        int kept = 0;
        for (int y = 1; y < mh - 1; ++y) {
            const std::uint8_t* r0 = src.ptr(0, y - 1);
            const std::uint8_t* r1 = src.ptr(0, y);
            const std::uint8_t* r2 = src.ptr(0, y + 1);
            std::uint8_t* out_r = dst.ptr(0, y);
            for (int x = 1; x < mw - 1; ++x) {
                if (r0[x - 1] > 127 && r0[x] > 127 && r0[x + 1] > 127 &&
                    r1[x - 1] > 127 && r1[x] > 127 && r1[x + 1] > 127 &&
                    r2[x - 1] > 127 && r2[x] > 127 && r2[x + 1] > 127) {
                    out_r[x] = 255;
                    ++kept;
                }
            }
        }
        return (kept > 0) ? dst : Image::from_view(src);
    };

    auto sample_mask_ratio = [](const ImageView& mask, double x720, double y720, double half_720) -> double {
        if (mask.empty()) return 0.0;
        const int mw = mask.width();
        const int mh = mask.height();
        const int x0 = std::clamp(static_cast<int>(std::floor((x720 - half_720) * mw / 1280.0)), 0, mw - 1);
        const int x1 = std::clamp(static_cast<int>(std::ceil((x720 + half_720) * mw / 1280.0)), x0, mw - 1);
        const int y0 = std::clamp(static_cast<int>(std::floor((y720 - half_720) * mh / 720.0)), 0, mh - 1);
        const int y1 = std::clamp(static_cast<int>(std::ceil((y720 + half_720) * mh / 720.0)), y0, mh - 1);
        int hits = 0;
        int total = 0;
        for (int y = y0; y <= y1; ++y) {
            const std::uint8_t* row = mask.ptr(0, y);
            for (int x = x0; x <= x1; ++x) {
                ++total;
                if (row[x] > 127) ++hits;
            }
        }
        return (total > 0) ? (static_cast<double>(hits) / static_cast<double>(total)) : 0.0;
    };

    // 去水陆地抽样帧差（屏蔽水面波纹与顶部/底部 HUD）：准确识别顶空气墙/礁石时的微小或无效移动。
    auto quick_land_motion = [](const ImageView& a, const ImageView& b, const ImageView& water_mask) -> double {
        if (a.empty() || b.empty() || a.width() != b.width() || a.height() != b.height() ||
            a.channels() < 3 || b.channels() < 3) {
            return 10.0;
        }
        const int w = a.width();
        const int h = a.height();
        const int mw = water_mask.width();
        const int mh = water_mask.height();
        double land_sum = 0.0;
        int land_cnt = 0;
        double all_sum = 0.0;
        int all_cnt = 0;
        for (int gy = 0; gy < 10; ++gy) {
            const int y = (h * (18 + gy * 6)) / 100; // y ∈ [18%, 72%] 避开上下 UI
            const std::uint8_t* ra = a.ptr(0, y);
            const std::uint8_t* rb = b.ptr(0, y);
            const std::uint8_t* wm_row = (!water_mask.empty() && mh > 0)
                ? water_mask.ptr(0, std::clamp(y * mh / std::max(1, h), 0, mh - 1))
                : nullptr;
            for (int gx = 0; gx < 16; ++gx) {
                const int x = (w * (10 + gx * 5)) / 100; // x ∈ [10%, 85%] 避开两侧按钮
                const int idx = x * a.channels();
                const double d = (std::abs(static_cast<int>(ra[idx]) - static_cast<int>(rb[idx])) +
                                  std::abs(static_cast<int>(ra[idx + 1]) - static_cast<int>(rb[idx + 1])) +
                                  std::abs(static_cast<int>(ra[idx + 2]) - static_cast<int>(rb[idx + 2]))) / 3.0;
                all_sum += d;
                ++all_cnt;
                bool is_water = false;
                if (wm_row != nullptr && mw > 0) {
                    const int mx = std::clamp(x * mw / std::max(1, w), 0, mw - 1);
                    is_water = (wm_row[mx] > 127);
                }
                if (!is_water) {
                    land_sum += d;
                    ++land_cnt;
                }
            }
        }
        if (land_cnt >= 20) return land_sum / static_cast<double>(land_cnt);
        return (all_cnt > 0) ? (all_sum / static_cast<double>(all_cnt)) : 10.0;
    };

    auto match_fish_after_step = [&](const std::vector<FishShadow>& fresh,
                                     double pred_x, double pred_y,
                                     bool recovering_from_lost) -> const FishShadow* {
        const FishShadow* best_f = nullptr;
        double best_score = 1e18;
        const double max_r = (recovering_from_lost ? 460.0 : 340.0) * s;
        for (const auto& f : fresh) {
            const double d_pred = std::hypot(static_cast<double>(f.cx) - pred_x,
                                             static_cast<double>(f.cy) - pred_y);
            const double d_player = estimate_topdown_fish_dist_720(*ctx.mapper, {f.cx, f.cy});
            if (!recovering_from_lost && d_pred > max_r) continue;
            if (recovering_from_lost && d_pred > max_r && d_player > 320.0) continue;
            double sc = recovering_from_lost ? (d_player * s + 0.35 * d_pred) : d_pred;
            if (f.is_gold != target.is_gold) sc += 140.0 * s;
            if (sc < best_score) {
                best_score = sc;
                best_f = &f;
            }
        }
        return best_f;
    };

    constexpr int kMaxLostSteps = 2;
    const double approach_t0 = ctx.clock->now_s();
    [[maybe_unused]] const double approach_init_d = out.final_dist_720;
    double commit_ux = 0.0;
    double commit_uy = -1.0;
    double rem_dist_720 = out.final_dist_720;
    double best_seen_dist_720 = out.final_dist_720;
    bool fish_visible = true;
    bool logged_lost_pursuit = false;
    bool saw_real_motion = false;
    int lost_steps = 0;
    int no_progress_streak = 0;
    int tiny_move_streak = 0;

    Image last_frame;
    Image last_raw_wmask;
    for (int step = 0; step < max_steps && !ctx.should_stop(); ++step) {
        if (fish_visible) {
            const double dx_720 = (static_cast<double>(target.cx) - center_x) / s;
            const double dy_720 = (static_cast<double>(target.cy) - player_y) / s;
            const double dist_720 = std::hypot(dx_720, dy_720);
            const double stop_dist = (step == 0) ? trigger_dist_720 : ideal_dist_720;
            out.final_dist_720 = dist_720;
            if (dist_720 <= stop_dist || dist_720 < 1.0) {
                break;
            }
            commit_ux = dx_720 / dist_720;
            commit_uy = dy_720 / dist_720;
            rem_dist_720 = dist_720;
        } else {
            if (lost_steps >= kMaxLostSteps) {
                break;
            }
        }

        const double cur_est_dist = std::max(rem_dist_720, 85.0);
        double safe_walk_px = fish_visible
            ? (cur_est_dist - ideal_dist_720)
            : std::max(85.0, cur_est_dist - ideal_dist_720);

        // 腐蚀 1px 剔除脚边薄浪泡沫，允许角色贴近真实水岸线（shore_dist<=24px 才停步），避免停在干沙滩。
        if (water_mask_fn) {
            if (last_frame.empty()) {
                if (auto cap = ctx.frames->capture(); cap.ok() && !cap.value.empty()) {
                    last_frame = std::move(cap.value);
                }
            }
            if (!last_frame.empty()) {
                last_raw_wmask = water_mask_fn(last_frame.view());
                if (!last_raw_wmask.empty()) {
                    const Image wmask = erode_mask_3x3(last_raw_wmask.view());
                    const double ahead_water = sample_mask_ratio(wmask.view(), 640.0 + commit_ux * 24.0, 420.0 + commit_uy * 24.0, 12.0);
                    double shore_dist_720 = cur_est_dist;
                    const double ray_max = std::min(cur_est_dist, 340.0);
                    for (double r = 16.0; r <= ray_max; r += 6.0) {
                        if (sample_mask_ratio(wmask.view(), 640.0 + commit_ux * r, 420.0 + commit_uy * r, 6.0) >= 0.50) {
                            shore_dist_720 = r;
                            break;
                        }
                    }
                    if (ahead_water >= 0.55 || shore_dist_720 <= 24.0) {
                        out.hit_waterline = true;
                        if (fish_visible) {
                            detail::emit_info(ctx, "俯视角估距 " + std::to_string(static_cast<int>(std::lround(cur_est_dist))) +
                                                       "px，前方已紧贴水岸线（岸距 " +
                                                       std::to_string(static_cast<int>(std::lround(shore_dist_720))) +
                                                       "px），停止继续靠前");
                        }
                        break;
                    }
                    const double shore_limit_px = std::max(0.0, shore_dist_720 - 18.0);
                    if (shore_limit_px < 32.0 || (shore_limit_px / 285.0) < 0.14) {
                        out.hit_waterline = true;
                        break;
                    }
                    safe_walk_px = std::min(safe_walk_px, shore_limit_px);
                }
            }
        }

        const bool gentle_approach = (trigger_dist_720 >= 270.0) || (max_steps <= 2 && trigger_dist_720 >= 200.0);
        const double max_move_px = gentle_approach ? 120.0 : 130.0;
        const double max_step_dur = gentle_approach ? 0.32 : 0.36;
        const double move_px = std::clamp(safe_walk_px, 32.0, max_move_px);
        const double step_dur = std::clamp(move_px / 285.0, 0.14, max_step_dur);
        const double move_angle = std::atan2(commit_uy, commit_ux);
        if (step == 0) {
            detail::emit_info(ctx, "俯视角估算鱼影距离 " + std::to_string(static_cast<int>(std::lround(cur_est_dist))) +
                                       "px（超出移动端舒适抛竿范围 " +
                                       std::to_string(static_cast<int>(std::lround(trigger_dist_720))) +
                                       "px），沿鱼影方向靠岸走近 " +
                                       std::to_string(static_cast<int>(std::lround(step_dur * 1000.0))) + "ms");
        } else if (!fish_visible && !logged_lost_pursuit) {
            logged_lost_pursuit = true;
            detail::emit_info(ctx, "追近途中鱼影暂隐，继续沿鱼影方向跟进寻觅……");
        }

        Image prev_step_frame = last_frame;
        if (!stick.step_move(move_angle, 0.88, step_dur, /*release_after=*/true)) {
            out.stalled = true;
            break;
        }
        ++out.steps_taken;
        ctx.clock->sleep_s(gentle_approach ? 0.04 : 0.06);
        if (ctx.should_stop()) break;

        auto cap = ctx.frames->capture();
        if (!cap.ok() || cap.value.empty()) break;
        last_frame = std::move(cap.value);

        // 去水陆地帧差判定无效/微小移动：单步 <2.0 直接判硬顶空气墙/静止帧，连续 2 步 <3.5 判微小移动提前收手。
        if (!prev_step_frame.empty()) {
            const double land_motion = quick_land_motion(prev_step_frame.view(), last_frame.view(), last_raw_wmask.view());
            if (land_motion < 2.0) {
                out.stalled = true;
                break;
            }
            if (land_motion < 3.5) {
                if (++tiny_move_streak >= 2) {
                    out.stalled = true;
                    break;
                }
            } else {
                tiny_move_streak = 0;
                saw_real_motion = true;
            }
        }

        const auto fresh = detect_fn(last_frame.view());
        const double pred_x = static_cast<double>(target.cx) - commit_ux * move_px * 0.85 * s;
        const double pred_y = static_cast<double>(target.cy) - commit_uy * move_px * 0.85 * s;
        const FishShadow* best_f = fresh.empty()
            ? nullptr
            : match_fish_after_step(fresh, pred_x, pred_y, /*recovering_from_lost=*/!fish_visible);
        if (best_f != nullptr) {
            target = *best_f;
            const double new_dist_720 = estimate_topdown_fish_dist_720(*ctx.mapper, {target.cx, target.cy});
            if (!fish_visible) {
                detail::emit_info(ctx, "沿鱼影方向跟进后重新锁定鱼影（估距 " +
                                           std::to_string(static_cast<int>(std::lround(new_dist_720))) + "px）");
            }
            fish_visible = true;
            lost_steps = 0;
            logged_lost_pursuit = false;
            rem_dist_720 = new_dist_720;
            out.final_dist_720 = new_dist_720;
            // 与历史最近实测距离比较：净拉近不足 15px 记 1 次无效推进，连续 2 次立刻收手不再空走。
            if ((best_seen_dist_720 - new_dist_720) < 15.0) {
                if (++no_progress_streak >= 2) {
                    out.stalled = true;
                    {
                        // 净拉近不足 15px 连续 2 次：追近跟影推不动的真"卡住"，单独标记为 approach_no_progress
                        JsonValue shot_meta = JsonValue::object();
                        shot_meta.set("best_dist_720", best_seen_dist_720);
                        shot_meta.set("final_dist_720", new_dist_720);
                        shot_meta.set("streak", no_progress_streak);
                        detail::emit_shot(ctx, "stuck", "approach_no_progress", "approach_no_progress", &shot_meta);
                    }
                    break;
                }
            } else {
                best_seen_dist_720 = new_dist_720;
                no_progress_streak = 0;
            }
        } else {
            fish_visible = false;
            ++lost_steps;
            out.lost_steps = lost_steps;
            target.cx = std::clamp(static_cast<int>(std::lround(pred_x)), safe.x + 8, safe.right() - 8);
            target.cy = std::clamp(static_cast<int>(std::lround(pred_y)), safe.y + 8, safe.bottom() - 8);
            rem_dist_720 = std::max(0.0, rem_dist_720 - move_px * 0.85);
            out.final_dist_720 = rem_dist_720;
        }
    }

    // 若追近结束时鱼影仍隐匿，先原地静候一拍复检；若估算已进入 <=305px 舒适射程则直接交给抛竿瞄准镜复核，仅在仍偏远时微扫寻鱼。
    if (!fish_visible && !ctx.should_stop() && out.steps_taken > 0) {
        ctx.clock->sleep_s(0.06);
        auto try_pick = [&](const ImageView& view) -> bool {
            const auto fresh = detect_fn(view);
            if (fresh.empty()) return false;
            const FishShadow* best_f = match_fish_after_step(
                fresh, center_x, safe.y + 260.0 * s, /*recovering_from_lost=*/true);
            if (best_f == nullptr) return false;
            target = *best_f;
            out.final_dist_720 = estimate_topdown_fish_dist_720(*ctx.mapper, {target.cx, target.cy});
            fish_visible = true;
            return true;
        };
        if (auto c0 = ctx.frames->capture(); c0.ok() && !c0.value.empty() && try_pick(c0.value.view())) {
            detail::emit_info(ctx, "停步复检重新锁定鱼影（估距 " +
                                       std::to_string(static_cast<int>(std::lround(out.final_dist_720))) + "px）");
        } else if (saw_real_motion && out.final_dist_720 > 305.0 && !ctx.should_stop()) {
            double peek_net_dx = 0.0;
            const double peek_moves[2] = {205.0, -410.0};
            for (double pdx : peek_moves) {
                if (ctx.should_stop()) break;
                (void)stick.drag_camera(pdx, 0.0, 4, 0.015, /*resume_move=*/false);
                peek_net_dx += pdx;
                ctx.clock->sleep_s(0.09);
                if (auto cp = ctx.frames->capture(); cp.ok() && !cp.value.empty() && try_pick(cp.value.view())) {
                    detail::emit_info(ctx, "沿鱼影方向左右微扫找回鱼影（估距 " +
                                               std::to_string(static_cast<int>(std::lround(out.final_dist_720))) + "px）");
                    break;
                }
            }
            if (fish_visible) {
                if (io_cam_dx != nullptr) *io_cam_dx += peek_net_dx;
            } else if (!ctx.should_stop() && std::abs(peek_net_dx) >= 1.0) {
                (void)stick.drag_camera(-peek_net_dx, 0.0, 4, 0.015, /*resume_move=*/false);
            }
        }
        // 复检/微扫重新锁定且未抵岸未卡滞时，若仍偏远 (>max(245, trigger_dist_720)) 补 1 步快速跟进拉入抛竿舒适区；
        // 补步前同样执行水岸线安全预算校验，步后先清空旧可见态并仅在重新检出时恢复 fish_visible。
        const double extra_step_thresh = std::max(245.0, trigger_dist_720);
        if (fish_visible && !out.hit_waterline && !out.stalled && out.final_dist_720 > extra_step_thresh && !ctx.should_stop()) {
            const double dx_f = (static_cast<double>(target.cx) - center_x) / s;
            const double dy_f = (static_cast<double>(target.cy) - player_y) / s;
            const double df = std::hypot(dx_f, dy_f);
            if (df > 1.0) {
                const double ux_f = dx_f / df;
                const double uy_f = dy_f / df;
                double safe_extra_px = df - ideal_dist_720;
                if (water_mask_fn) {
                    if (auto wcap = ctx.frames->capture(); wcap.ok() && !wcap.value.empty()) {
                        last_frame = std::move(wcap.value);
                        last_raw_wmask = water_mask_fn(last_frame.view());
                        if (!last_raw_wmask.empty()) {
                            const Image wmask = erode_mask_3x3(last_raw_wmask.view());
                            const double ahead_water =
                                sample_mask_ratio(wmask.view(), 640.0 + ux_f * 24.0, 420.0 + uy_f * 24.0, 12.0);
                            double shore_dist_720 = df;
                            const double ray_max = std::min(df, 340.0);
                            for (double r = 16.0; r <= ray_max; r += 6.0) {
                                if (sample_mask_ratio(wmask.view(), 640.0 + ux_f * r, 420.0 + uy_f * r, 6.0) >= 0.50) {
                                    shore_dist_720 = r;
                                    break;
                                }
                            }
                            const double shore_limit_px = std::max(0.0, shore_dist_720 - 18.0);
                            if (ahead_water >= 0.55 || shore_dist_720 <= 24.0 ||
                                shore_limit_px < 32.0 || (shore_limit_px / 285.0) < 0.14) {
                                out.hit_waterline = true;
                            } else {
                                safe_extra_px = std::min(safe_extra_px, shore_limit_px);
                            }
                        }
                    }
                }
                if (!out.hit_waterline && safe_extra_px >= 32.0 && (safe_extra_px / 285.0) >= 0.14) {
                    const double dur_f = std::clamp(safe_extra_px / 285.0, 0.14, 0.34);
                    if (stick.step_move(std::atan2(uy_f, ux_f), 0.88, dur_f, /*release_after=*/true)) {
                        ++out.steps_taken;
                        fish_visible = false;
                        ctx.clock->sleep_s(0.06);
                        if (auto cf = ctx.frames->capture(); cf.ok() && !cf.value.empty()) {
                            (void)try_pick(cf.value.view());
                        }
                    } else {
                        out.stalled = true;
                    }
                }
            }
        }
    }

    out.reacquired = fish_visible;
    if (fish_visible) {
        out.final_dist_720 = estimate_topdown_fish_dist_720(*ctx.mapper, {target.cx, target.cy});
    }
    const double approach_s = std::max(0.0, ctx.clock->now_s() - approach_t0);
    if (FishingFunnel* af = active_fishing_funnel()) {
        af->record_stage_s(FunnelStage::AlignApproach, approach_s);
    }
    PETIT_DBG_LOG(ctx, "[TELEM][APPROACH] algo=" + std::string(active_fishing_algo()) +
                           " ms=" + std::to_string(static_cast<int>(std::lround(approach_s * 1000.0))) +
                           " steps=" + std::to_string(out.steps_taken) +
                           " lost=" + std::to_string(out.lost_steps) +
                           " water=" + std::to_string(out.hit_waterline ? 1 : 0) +
                           " stall=" + std::to_string(out.stalled ? 1 : 0) +
                           " reacq=" + std::to_string(out.reacquired ? 1 : 0) +
                           " dist=" + std::to_string(static_cast<int>(std::lround(approach_init_d))) +
                           "->" + std::to_string(static_cast<int>(std::lround(out.final_dist_720))) + "px");
    return out;
}

FishAttemptResult attempt_fish_with_stamina_retry(
    TaskContext& ctx,
    VirtualJoystick& stick,
    const PatrolFishingConfig& cfg,
    IlluminantCache& illum,
    PatrolFishingResult& res,
    double& last_call_check_t,
    FishShadow target,
    bool strict_hit,
    bool cancel_down,
    OceanSide side,
    const std::function<std::vector<FishShadow>(const ImageView&)>& detect_fn,
    bool guard_competitor = false,
    const ImageView& canal_mask_small = {},
    double deadline_s = 1e18,
    double* io_aim_cam_dx = nullptr,
    const std::function<std::vector<FishShadow>(const ImageView&)>& aim_detect_fn = {},
    const std::function<void()>& refresh_aim_cache_fn = {},
    const std::function<Image(const ImageView&)>& approach_water_mask_fn = {},
    PatrolSessionStats* session_stats = nullptr,
    std::optional<double> initial_body_heading_screen_deg = std::nullopt) {
    const CastStrategyProfile prof = resolve_cast_strategy_profile(cfg.cast_strategy);
    // 进抛竿前强制释放任何残留镜头按住，防止 contact 1 与抛竿 contact 0 并发抢占。
    stick.release_camera(TouchReleaseReason::Interact);
    auto fishing_timing = RouteMetrics::measure_active(ctx, RoutePhase::Fishing);
    bool stamina_retried = false;
    bool invalid_knob_retried = false;
    bool clamped_turn_retried = false;
    int escaped_retries = 0;
    constexpr int kMaxEscapedRetries = 2;
    std::optional<double> tracked_body_heading_deg = initial_body_heading_screen_deg;
    const auto& live_detect_fn = aim_detect_fn ? aim_detect_fn : detect_fn;
    while (!ctx.should_stop()) {
        if (ctx.clock->now_s() >= deadline_s) {
            fishing_timing.finish(RouteResult::Timeout);
            return FishAttemptResult::Aborted;
        }
        // 按策略决定是否做双帧 0.08s 初速预采样：
        // v034_classic 始终采样注入初速；mobile_refined 首次 ONNX 跳过；center_recheck/flick_cast 关闭提前量不采样。
        std::optional<std::pair<double, double>> init_vel;
        const bool need_pre_vel_probe =
            prof.predictive_lead &&
            (!prof.skip_initial_onnx_vel_probe || !target.from_onnx || escaped_retries > 0 || clamped_turn_retried);
        if (need_pre_vel_probe && live_detect_fn && ctx.frames && ctx.clock && ctx.mapper &&
            ctx.vision && ctx.vision->bobber.has_templates() && !ctx.should_stop()) {
            const double s = std::max(0.25, ctx.mapper->scale());
            const double match_r = 130.0 * s;
            auto match_nearest = [&](const std::vector<FishShadow>& list, const FishShadow& ref) -> const FishShadow* {
                const FishShadow* best = nullptr;
                double best_d = match_r + 1.0;
                for (const auto& f : list) {
                    const double d = std::hypot(static_cast<double>(f.cx - ref.cx),
                                                static_cast<double>(f.cy - ref.cy));
                    if (d <= match_r && d < best_d) {
                        best_d = d;
                        best = &f;
                    }
                }
                return best;
            };
            if (auto c1 = ctx.frames->capture(); c1.ok() && !c1.value.empty()) {
                const double t1 = ctx.clock->now_s();
                const auto f1s = live_detect_fn(c1.value.view());
                if (const FishShadow* m1 = match_nearest(f1s, target); m1 != nullptr) {
                    target = *m1;
                    if (!ctx.should_stop()) {
                        ctx.clock->sleep_s(0.08);
                    }
                    if (!ctx.should_stop()) {
                        if (auto c2 = ctx.frames->capture(); c2.ok() && !c2.value.empty()) {
                            const double t2 = ctx.clock->now_s();
                            const double dt = t2 - t1;
                            if (dt >= 0.04) {
                                const auto f2s = live_detect_fn(c2.value.view());
                                if (const FishShadow* m2 = match_nearest(f2s, target); m2 != nullptr) {
                                    const double vx = static_cast<double>(m2->cx - target.cx) / dt;
                                    const double vy = static_cast<double>(m2->cy - target.cy) / dt;
                                    const double sp = std::hypot(vx, vy);
                                    target = *m2;
                                    if (sp >= 4.0 * s && sp <= 220.0 * s) {
                                        init_vel = std::make_pair(vx, vy);
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
        if (ctx.should_stop()) {
            fishing_timing.finish(RouteResult::Cancelled);
            return FishAttemptResult::Aborted;
        }
        // #712 按下抛竿前强制身体朝向预对准门禁（|θ_fish - ψ_body| <= 45°）：
        // 若此前仅转镜未转身（或鱼影在侧后方/近距盲区），短推左摇杆 0.08-0.12s 面向鱼影再长按抛竿，根治背身死锁干沙红叉；
        // 若 center_camera_on_fish 已完成身体朝向对齐且当前偏角 <= 45°，则零冗余推杆直接起手抛竿。
        if (ctx.mapper != nullptr && ctx.clock != nullptr && !ctx.should_stop()) {
            const double body_heading_screen_deg = tracked_body_heading_deg.has_value()
                ? *tracked_body_heading_deg
                : ((io_aim_cam_dx != nullptr)
                       ? (-std::clamp(*io_aim_cam_dx, -1200.0, 1200.0) * stick.effective_deg_per_camera_px720())
                       : 0.0);
            const auto pre_align = ensure_body_facing_fish_before_cast(
                ctx, stick, {target.cx, target.cy}, body_heading_screen_deg,
                /*mid_oblique_pitch=*/false, /*adjust_too_close_sector=*/true);
            tracked_body_heading_deg = pre_align.new_body_heading_screen_deg;
            if (pre_align.aligned_pushed && live_detect_fn && ctx.frames && !ctx.should_stop()) {
                if (auto fc = ctx.frames->capture(); fc.ok() && !fc.value.empty()) {
                    const auto fresh = live_detect_fn(fc.value.view());
                    const double s_pa = std::max(0.25, ctx.mapper->scale());
                    const FishShadow* best_f = nullptr;
                    double best_d = 1e18;
                    for (const auto& f : fresh) {
                        const double d = std::hypot(static_cast<double>(f.cx - target.cx),
                                                    static_cast<double>(f.cy - target.cy));
                        if (d < best_d) {
                            best_d = d;
                            best_f = &f;
                        }
                    }
                    if (best_f != nullptr && best_d <= 220.0 * s_pa) {
                        target = *best_f;
                    }
                }
            }
        }
        const double eff_max_aim_s = prof.fast_damped_first_jump ? 2.8 : 5.5;
        const AimCastOutcome ar = aim_and_cast_reticle_guarded(
            ctx, {target.cx, target.cy}, 0.35, eff_max_aim_s, strict_hit, cancel_down,
            side, guard_competitor, canal_mask_small, live_detect_fn, init_vel, cfg.cast_strategy,
            {}, {}, cfg.use_onnx);
        if (ar.status == AimCastStatus::Stopped || ctx.should_stop()) {
            fishing_timing.finish(RouteResult::Cancelled);
            return FishAttemptResult::Aborted;
        }
        if (ar.status == AimCastStatus::CaptureFailed) {
            fishing_timing.finish(RouteResult::Failed);
            res.ok = false;
            res.message = "瞄准期间截屏失败";
            return FishAttemptResult::Aborted;
        }
        if (ar.competitor_aborted) {
            fishing_timing.finish(RouteResult::Cancelled);
            return FishAttemptResult::CompetitorAborted;
        }
        // #712 t=0.30s 右下红球极速早停后自动强制转向面对鱼影并重瞄一次，避免白丢有效鱼影；
        // 使用独立 invalid_knob_retried 标志不占用后续 Clamped 超距重试额度，并刷新鱼影坐标与必要转镜居中，避免重试斜抛超距。
        if (ar.invalid_knob_early_abort && !invalid_knob_retried && !ctx.should_stop()) {
            invalid_knob_retried = true;
            const double cur_heading_deg = tracked_body_heading_deg.value_or(0.0);
            const auto forced_align = ensure_body_facing_fish_before_cast(
                ctx, stick, {target.cx, target.cy}, cur_heading_deg,
                /*mid_oblique_pitch=*/false, /*adjust_too_close_sector=*/false, /*force_align=*/true);
            tracked_body_heading_deg = forced_align.new_body_heading_screen_deg;
            if (refresh_aim_cache_fn) {
                refresh_aim_cache_fn();
            }
            if (live_detect_fn && ctx.frames && ctx.mapper && !ctx.should_stop()) {
                if (auto fc = ctx.frames->capture(); fc.ok() && !fc.value.empty()) {
                    const auto fresh = live_detect_fn(fc.value.view());
                    const double s_rf = std::max(0.25, ctx.mapper->scale());
                    const FishShadow* best_f = nullptr;
                    double best_d = 1e18;
                    for (const auto& f : fresh) {
                        const double d = std::hypot(static_cast<double>(f.cx - target.cx),
                                                    static_cast<double>(f.cy - target.cy));
                        if (d < best_d) {
                            best_d = d;
                            best_f = &f;
                        }
                    }
                    if (best_f != nullptr && best_d <= 240.0 * s_rf) {
                        target = *best_f;
                    }
                    const Rect safe_rf = ctx.mapper->safe_rect();
                    const double mid_x_rf = static_cast<double>(safe_rf.x) + static_cast<double>(safe_rf.w) * 0.5;
                    if (std::abs(static_cast<double>(target.cx) - mid_x_rf) / s_rf > 110.0) {
                        double extra_cam_dx = (io_aim_cam_dx != nullptr) ? *io_aim_cam_dx : 0.0;
                        double recentered_deg = 9999.0;
                        center_camera_on_fish(ctx, stick, target, detect_fn, extra_cam_dx,
                                              prof.clamp_retry_cam_max_total_dx, 2, cfg.cast_strategy,
                                              std::nullopt, &recentered_deg);
                        if (io_aim_cam_dx != nullptr) {
                            *io_aim_cam_dx = extra_cam_dx;
                        }
                        if (recentered_deg < 9000.0) {
                            tracked_body_heading_deg = recentered_deg;
                        }
                        if (refresh_aim_cache_fn) {
                            refresh_aim_cache_fn();
                        }
                    }
                }
            }
            continue;
        }
        bool cast_rejected_is_stamina = false;
        if (ar.status == AimCastStatus::CastRejected || ar.cast_rejected) {
            if (!ar.last_frame.empty() && has_no_stamina_toast(ctx, ar.last_frame.view(), /*allow_ocr=*/true)) {
                cast_rejected_is_stamina = true;
            } else {
                fishing_timing.finish(RouteResult::Failed);
                return FishAttemptResult::CastRejected;
            }
        }

        // 手机端单指抛竿摇杆半径与射程均受限：首次触限时接续鱼身最新坐标重新转屏居中、再尝试靠岸走近后重瞄一次。
        if (ar.status == AimCastStatus::Clamped && !clamped_turn_retried && !ctx.should_stop()) {
            auto retry_timing = RouteMetrics::measure_active(ctx, RoutePhase::Retry);
            clamped_turn_retried = true;
            if (ar.final_fish.x > 0 || ar.final_fish.y > 0) {
                target.cx = ar.final_fish.x;
                target.cy = ar.final_fish.y;
            }
            detail::emit_info(ctx, "浮标触及限位，按鱼身最新坐标 (" + std::to_string(target.cx) + "," +
                                       std::to_string(target.cy) + ") 重新转屏靠岸并重瞄一次……");
            double extra_cam_dx = (io_aim_cam_dx != nullptr) ? *io_aim_cam_dx : 0.0;
            center_camera_on_fish(ctx, stick, target, detect_fn, extra_cam_dx,
                                  prof.clamp_retry_cam_max_total_dx, prof.clamp_retry_cam_max_iters, cfg.cast_strategy);
            if (approach_water_mask_fn) {
                const double retry_trigger_720 = prof.fast_damped_first_jump ? 215.0 : 155.0;
                const double retry_ideal_720 = prof.fast_damped_first_jump ? 185.0 : 130.0;
                const int retry_max_steps = prof.fast_damped_first_jump ? 1 : 4;
                const auto ap_retry = approach_fish_in_topdown_view(
                    ctx, stick, target, detect_fn, approach_water_mask_fn,
                    retry_trigger_720, retry_ideal_720,
                    retry_max_steps, &extra_cam_dx);
                if (prof.recenter_after_approach && ap_retry.reacquired && ctx.mapper && !ctx.should_stop()) {
                    const double s_r = std::max(0.25, ctx.mapper->scale());
                    const Rect safe_r = ctx.mapper->safe_rect();
                    const double mid_x_r = static_cast<double>(safe_r.x) + static_cast<double>(safe_r.w) * 0.5;
                    if (std::abs(static_cast<double>(target.cx) - mid_x_r) / s_r > 45.0) {
                        center_camera_on_fish(ctx, stick, target, detect_fn, extra_cam_dx,
                                              prof.recenter_max_total_dx, prof.recenter_max_iters, cfg.cast_strategy);
                    }
                }
            }
            if (io_aim_cam_dx != nullptr) {
                *io_aim_cam_dx = extra_cam_dx;
            }
            if (refresh_aim_cache_fn) {
                refresh_aim_cache_fn();
            }
            continue;
        }

        bool hit_stamina = ar.stamina_exhausted || cast_rejected_is_stamina;
        Image stamina_frame = ar.last_frame;
        if (!hit_stamina) {
            if (!ar.cast_released) {
                fishing_timing.finish(RouteResult::Failed);
                return (ar.status == AimCastStatus::Clamped) ? FishAttemptResult::OutOfRange : FishAttemptResult::Missed;
            }
            ++res.casts_attempted;
            const std::optional<Point> b_hint =
                (ar.final_bobber.x > 0 || ar.final_bobber.y > 0) ? std::optional<Point>(ar.final_bobber) : std::nullopt;
            const CastReelOutcome co =
                run_one_bite_and_reel(ctx, cfg, illum, res, last_call_check_t, &stamina_frame, deadline_s,
                                      b_hint, session_stats, target.is_gold);
            if (co == CastReelOutcome::Caught) {
                fishing_timing.finish(RouteResult::Ok);
                return FishAttemptResult::Caught;
            }
            if (co == CastReelOutcome::Stopped || co == CastReelOutcome::CaptureFailed) {
                fishing_timing.finish(co == CastReelOutcome::Stopped ? RouteResult::Cancelled : RouteResult::Failed);
                return FishAttemptResult::Aborted;
            }
            if (co == CastReelOutcome::CastRejected) {
                fishing_timing.finish(RouteResult::Failed);
                return FishAttemptResult::CastRejected;
            }
            if (co == CastReelOutcome::Escaped) {
                // 紫鱼/拉线鱼脱钩或断线后若鱼影仍在原处，严禁直接拉黑走开，原地等待回空闲后重锁补抛（最多 2 次）。
                stick.release_camera(TouchReleaseReason::Interact);
                stick.release_move(TouchReleaseReason::Interact);
                if (escaped_retries < kMaxEscapedRetries && detect_fn && !ctx.should_stop()) {
                    auto retry_timing = RouteMetrics::measure_active(ctx, RoutePhase::Retry);
                    ctx.clock->sleep_s(0.30);
                    if (ctx.frames && !ctx.should_stop()) {
                        if (auto ec = ctx.frames->capture(); ec.ok() && !ec.value.empty()) {
                            (void)retract_if_line_still_active(ctx, ec.value.view(), 0.15);
                        }
                    }
                    const auto refreshed = reacquire_nearby_fish(
                        ctx, target, detect_fn, nullptr, 265.0, /*max_frames=*/4, /*interval_s=*/0.16);
                    if (refreshed.has_value()) {
                        ++escaped_retries;
                        target = refreshed->fish;
                        clamped_turn_retried = false;
                        detail::emit_info(ctx, "鱼影脱钩后仍在附近 (" + std::to_string(target.cx) + "," +
                                                   std::to_string(target.cy) + ")，原地重锁补抛第 " +
                                                   std::to_string(escaped_retries) + "/" +
                                                   std::to_string(kMaxEscapedRetries) + " 次……");
                        double extra_cam_dx = (io_aim_cam_dx != nullptr) ? *io_aim_cam_dx : 0.0;
                        center_camera_on_fish(ctx, stick, target, detect_fn, extra_cam_dx,
                                              prof.clamp_retry_cam_max_total_dx, prof.clamp_retry_cam_max_iters,
                                              cfg.cast_strategy);
                        if (io_aim_cam_dx != nullptr) {
                            *io_aim_cam_dx = extra_cam_dx;
                        }
                        if (refresh_aim_cache_fn) {
                            refresh_aim_cache_fn();
                        }
                        retry_timing.finish(RouteResult::Recovered);
                        continue;
                    }
                    retry_timing.finish(RouteResult::Failed);
                }
                fishing_timing.finish(RouteResult::Failed);
                return FishAttemptResult::Missed;
            }
            if (co == CastReelOutcome::Miss) {
                fishing_timing.finish(RouteResult::Failed);
                return FishAttemptResult::Missed;
            }
            hit_stamina = (co == CastReelOutcome::StaminaExhausted);
        }

        // 命中体力耗尽：收竿 -> 安全补食 -> 原地重锁同品质鱼影补抛一次。
        stick.release_camera();
        stick.release_move();
        if (!cfg.auto_eat || ctx.food == nullptr) {
            fishing_timing.finish(RouteResult::Failed);
            return FishAttemptResult::StaminaStop;
        }
        auto retry_timing = RouteMetrics::measure_active(ctx, RoutePhase::Retry);
        (void)retract_if_line_still_active(ctx, stamina_frame.view(), 0.18);
        AutoEatConfig ecfg{};
        ecfg.defer_when_slot_hidden = false;
        bool pre_blocked = false;
        AutoEatResult er = run_safe_eat_guarded(ctx, ecfg, /*force_attempt=*/true, 2.6, 0.12, &pre_blocked);
        res.eat_attempts += er.attempts;
        if (pre_blocked && !ctx.should_stop() && ctx.hud_probe != nullptr && ctx.frames != nullptr) {
            if (auto retry_cap = ctx.frames->capture();
                retry_cap.ok() && !retry_cap.value.empty() &&
                !ctx.hud_probe->is_rod_equipped(retry_cap.value.view(), *ctx.mapper)) {
                detail::ensure_rod_equipped(ctx, retry_cap.value.view());
                pre_blocked = false;
                er = run_safe_eat_guarded(ctx, ecfg, /*force_attempt=*/true, 2.6, 0.12, &pre_blocked);
                res.eat_attempts += er.attempts;
            }
        }
        const bool eat_ok = !pre_blocked && (er.outcome == EatOutcome::AteRestored ||
                                             er.outcome == EatOutcome::OvereatDismissed);
        if (!eat_ok) {
            retry_timing.finish(RouteResult::Failed);
            fishing_timing.finish(RouteResult::Failed);
            return FishAttemptResult::StaminaStop;
        }
        if (stamina_retried || !detect_fn) {
            retry_timing.finish(RouteResult::Failed);
            fishing_timing.finish(RouteResult::Failed);
            return FishAttemptResult::Missed;
        }
        stamina_retried = true;
        detail::emit_info(ctx, "体力已恢复，原地重锁原鱼影并补抛一次……");
        const auto refreshed = reacquire_nearby_fish(
            ctx, target, detect_fn, nullptr, kReacquireFishRadiusPx720, /*max_frames=*/3, /*interval_s=*/0.15);
        if (!refreshed.has_value()) {
            detail::emit_info(ctx, "补食后原鱼影已游离，恢复巡逻");
            retry_timing.finish(RouteResult::Failed);
            fishing_timing.finish(RouteResult::Failed);
            return FishAttemptResult::Missed;
        }
        retry_timing.finish(RouteResult::Recovered);
        target = refreshed->fish;
    }
    fishing_timing.finish(RouteResult::Cancelled);
    return FishAttemptResult::Aborted;
}

// 守卫式海岸移动：每 step_s 检查前方海面/岸道/丢海/木码头/草地内陆边界/卡顿，防止绕障冲进深海、退回木坡道或扎进草地纵深。
GuardWalkStatus walk_coastal_guarded(TaskContext& ctx,
                                     VirtualJoystick& stick,
                                     nav::NavSession& nav,
                                     double angle_rad,
                                     double duration_s,
                                     OceanSide side,
                                     double desired_offset_px,
                                     bool stop_on_ocean,
                                     bool stop_on_front_ocean,
                                     bool stop_on_shore_lane,
                                     bool stop_if_ocean_lost,
                                     double min_ocean_ratio = 0.075,
                                     // 巡航采样步长。每拍都要做一次 320x192 ONNX 分割 + 白浪扩张，
                                     // 推理耗时实际压在行进速度上：0.12s 一拍时“走一步停一下”，
                                     // 实测鱼影发现率只有 1 个/82 秒。放到 0.18s 后相同距离下
                                     // 分割次数少 1/3，而停步保护最多晚 0.18s（远小于碰撞容错）。
                                     double step_s = 0.18,
                                     int stall_confirm_ticks = 3,
                                     double* out_elapsed_s = nullptr,
                                     bool stop_on_pier = false,
                                     const CoastalSegmenterAI* seg_ai = nullptr,
                                     bool require_deep_ocean_stop = false,
                                     double move_mag = 1.0,
                                     bool stop_on_inland_terrain = false,
                                     bool blind_bridge_terrain_guard = false,
                                     bool* out_hit_inland_terrain = nullptr) {
    if (out_hit_inland_terrain != nullptr) {
        *out_hit_inland_terrain = false;
    }
    struct StickGuard {
        VirtualJoystick& stick_ref;
        ~StickGuard() noexcept { stick_ref.release_move(); }
    } stick_guard{stick};

    const double clamped_mag = std::clamp(move_mag, 0.25, 1.0);
    const double t0 = ctx.clock->now_s();
    double elapsed = 0.0;
    double last_jump_s = -1e9;
    int stall_cnt = 0;
    int idle_joy_streak = 0;
    bool idle_joy_reseated = false;
    Image prev_f;
    while ((duration_s - elapsed) > 1e-4 && !ctx.should_stop()) {
        const double seg = std::min(step_s, duration_s - elapsed);
        (void)stick.step_move(angle_rad, clamped_mag, seg, /*release_after=*/false);
        nav::record_kinematic_step(nav, angle_rad, clamped_mag, seg);
        elapsed = ctx.clock->now_s() - t0;

        auto cap = ctx.frames->capture();
        if (!cap.ok()) {
            if (out_elapsed_s) *out_elapsed_s = elapsed;
            return GuardWalkStatus::Stopped;
        }
        const ImageView fv = cap.value.view();
        if (ctx.mapper != nullptr && stick.is_multitouch() && stick.is_move_held() &&
            VirtualJoystick::is_hud_joystick_idle(fv, *ctx.mapper, stick.calibrated_center())) {
            if (++idle_joy_streak >= 2 && !idle_joy_reseated) {
                idle_joy_streak = 0;
                idle_joy_reseated = true;
                stick.release_camera(TouchReleaseReason::Interact);
                (void)stick.reseat(angle_rad, clamped_mag, 0.06);
                stall_cnt = 0;
                prev_f = {};
                continue;
            }
        } else {
            idle_joy_streak = 0;
        }
        if (nav.auto_jump_on_prompt() &&
            ctx.mapper != nullptr && (ctx.clock->now_s() - last_jump_s) >= 0.55 &&
            JumpPromptDetector::is_visible(fv, *ctx.mapper)) {
            (void)stick.tap_slot("jump_button", 0.05, /*resume_move=*/true);
            last_jump_s = ctx.clock->now_s();
            stall_cnt = 0;
        }
        Image motion_water_mask;
        if (stop_on_ocean || stop_on_front_ocean || stop_on_shore_lane || stop_if_ocean_lost ||
            stop_on_pier || stop_on_inland_terrain) {
            const CoastalSceneSegment scene = segment_coastal_scene(fv, seg_ai, ctx.mapper, true, resolve_patrol_beach_seg(ctx, seg_ai, true), false);
            const OceanSegmentResult& oc = scene.ocean;
            motion_water_mask = oc.mask_small.clone();
            const Image& pier_mask = scene.pier_mask_small;
            if (stop_on_pier) {
                const PierObstacleState pst = analyze_pier_obstacle(pier_mask.view());
                if (is_pier_guarded_walk_blocked(pst)) {
                    if (out_elapsed_s) *out_elapsed_s = elapsed;
                    return GuardWalkStatus::Pier;
                }
            }
            Image surf_mask;
            ImageView mask_v = (require_deep_ocean_stop && !scene.raw_deep_mask_small.empty())
                                   ? scene.raw_deep_mask_small.view()
                                   : oc.mask_small.view();
            if (!require_deep_ocean_stop && oc.ocean_ratio >= 0.02) {
                surf_mask = extend_ocean_with_surf(fv, oc.mask_small.view(), pier_mask.view());
                if (!surf_mask.empty()) mask_v = surf_mask.view();
            }
            const auto ca = analyze_coastline(mask_v, side, desired_offset_px);
            const double stop_oc_ratio = require_deep_ocean_stop ? scene.raw_deep_ocean_ratio : ca.ocean_ratio;
            if (stop_on_front_ocean && ca.ahead_corridor_water_ratio >= 0.22 &&
                (!require_deep_ocean_stop || scene.raw_deep_ocean_ratio >= 0.065)) {
                if (out_elapsed_s) *out_elapsed_s = elapsed;
                return GuardWalkStatus::Ocean;
            }
            if (stop_on_shore_lane && side != OceanSide::None && stop_oc_ratio >= 0.14 &&
                ca.steer_err_x_720.has_value()) {
                const bool on_lane = (side == OceanSide::Left && *ca.steer_err_x_720 >= -85.0) ||
                                     (side == OceanSide::Right && *ca.steer_err_x_720 <= 85.0);
                if (on_lane) {
                    if (out_elapsed_s) *out_elapsed_s = elapsed;
                    return GuardWalkStatus::Ocean;
                }
            }
            if (stop_on_ocean && stop_oc_ratio >= 0.10) {
                if (out_elapsed_s) *out_elapsed_s = elapsed;
                return GuardWalkStatus::Ocean;
            }
            if (stop_on_inland_terrain &&
                detail::should_abort_inland_bypass_for_terrain(fv, scene, ca.ocean_ratio, blind_bridge_terrain_guard)) {
                if (out_elapsed_s) *out_elapsed_s = elapsed;
                if (out_hit_inland_terrain != nullptr) *out_hit_inland_terrain = true;
                return GuardWalkStatus::OceanLost;
            }
            if (stop_if_ocean_lost &&
                (ca.ocean_ratio < min_ocean_ratio ||
                 petit::coastal::is_inland_boundary_exceeded(scene, ca.ocean_ratio, min_ocean_ratio))) {
                if (out_elapsed_s) *out_elapsed_s = elapsed;
                return GuardWalkStatus::OceanLost;
            }
        }
        if (!prev_f.empty()) {
            if (symmetric_bypass_scene_motion(prev_f.view(), fv, side, motion_water_mask.view()) < 1.25) {
                if (++stall_cnt >= stall_confirm_ticks) {
                    if (out_elapsed_s) *out_elapsed_s = elapsed;
                    return GuardWalkStatus::Stalled;
                }
            } else {
                stall_cnt = 0;
            }
        }
        prev_f = std::move(cap.value);
    }
    if (out_elapsed_s) *out_elapsed_s = elapsed;
    return ctx.should_stop() ? GuardWalkStatus::Stopped : GuardWalkStatus::Done;
}

// 抬头平视主海面扫描占比：复用既有天空过滤，剔除 ONNX 平视域外绿草假阳性（实机 t0288s/t0342s）
// 与草地仰视触顶纯深蓝天（无暖沙滩支撑）误判。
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

bool scan_360_in_place(TaskContext& ctx,
                       VirtualJoystick& stick,
                       nav::NavSession& nav,
                       double deadline,
                       bool raised,
                       OceanSide& out_side,
                       double desired_offset_px = 165.0,
                       const CoastalSegmenterAI* seg_ai = nullptr,
                       bool require_turn = false,
                       // 扫完圈后要求超视内仍有这么多深海才算“找到海岸”。
                       // 宽视角参考值 0.065 偏高，手机窄视角下扫到 1.5%~4% 的
                       // 远海带是常态，6.5% 会把前面的扫圈与行走全部作废，
                       // 然后直接掉进地图寻路→连续 2 次失败→整轮重启。
                       double deep_confirm_min = 0.025,
                       double* out_net_yaw_dx = nullptr,
                       double max_sweep_s = 0.0,
                       double force_scan_sign = 0.0,
                       bool startup_land_veto = false) {
    if (out_net_yaw_dx != nullptr) {
        *out_net_yaw_dx = 0.0;
    }
    if (ctx.should_stop() || ctx.clock->now_s() >= deadline) {
        return false;
    }
    stick.release_move();
    const double scan_start_t = ctx.clock->now_s();

    double raised_dy_total = 0.0;
    double net_yaw_dx = 0.0;
    struct ScanExitGuard {
        TaskContext& ctx_ref;
        VirtualJoystick& stick_ref;
        double& raised_ref;
        double& yaw_ref;
        double* out_yaw_ptr;

        void restore_pitch_now() noexcept {
            if (raised_ref <= 1e-3) return;
            // 下压等量 +dy 后再补压 +90.0 确保稳回顶部全俯视。
            const double to_restore = raised_ref + 90.0;
            raised_ref = 0.0;
            if (ctx_ref.should_stop()) return;
            try {
                double rem = to_restore;
                while (rem > 1e-3 && !ctx_ref.should_stop()) {
                    const double seg = std::min(130.0, rem);
                    (void)stick_ref.drag_camera(0.0, seg, 4, 0.015, false);
                    rem -= seg;
                }
                if (!ctx_ref.should_stop()) {
                    ctx_ref.clock->sleep_s(0.06);
                }
            } catch (...) {
            }
        }

        ~ScanExitGuard() noexcept {
            if (out_yaw_ptr != nullptr) {
                *out_yaw_ptr = yaw_ref;
            }
            restore_pitch_now();
            stick_ref.release_move();
        }
    } exit_guard{ctx, stick, raised_dy_total, net_yaw_dx, out_net_yaw_dx};

    constexpr double kStepDx = 220.0;
    const double step_dx_used = kStepDx;
    // 统一消费在线标定或 DPI 补偿默认水平转镜灵敏度（720P@240dpi 0.215°/px -> 10 步满一圈 360°，
    // 1080P@280dpi 0.264°/px -> 9 步满一圈；220px 单段不触发分段停顿），消除旧 0.112°/px 硬编码导致的双倍空转。
    const double eff_dpp = stick.effective_deg_per_camera_px720(nav.calibrated_deg_per_camera_px());
    const int total_steps = std::clamp(
        static_cast<int>(std::ceil(360.0 / (step_dx_used * eff_dpp))) + 2, 9, 18);
    const double scan_sign =
        (std::abs(force_scan_sign) > 1e-6)
            ? ((force_scan_sign > 0.0) ? 1.0 : -1.0)
            : ((out_side == OceanSide::Left) ? -1.0 : 1.0);

    struct PitchStage {
        double raise_dy = 0.0;
        double exclude_top = 0.0;
    };
    std::vector<PitchStage> stage_specs;
    double immediate_min = 0.05;
    constexpr double kSliverMin = 0.015;
    if (raised) {
        // 先抬到平视（180px）转一圈；仍看不到再抬 90px（总计 -270px，绝不仰天看星空）。
        // 常规主扫描维持 0.30/0.38 顶部天空过滤红线，顶部 y∈[0%,43%] 地平线远海统一交由带暖沙滩结构校验的
        // evaluate_horizon_coast_candidate 接管，兼顾纯蓝天 0 误报与草地望海精准锁定。
        stage_specs = {{180.0, 0.30}, {90.0, 0.38}};
        immediate_min = 0.08;
    } else {
        stage_specs = {{0.0, 0.0}};
        immediate_min = 0.05;
    }

    bool found = false;
    bool locked_early = false;
    bool locked_via_horizon = false;
    bool locked_via_open_beach = false;
    int horizontal_steps_done = 0;
    double best_ratio = 0.0;
    double locked_raw_ratio = 0.0;
    double locked_horizon_cx = 0.5;
    Image locked_ext_mask;
    Image locked_raw_mask;

    auto eval_scan_ratio = [&](const ImageView& fv, const ImageView& ext_v, double exclude_top,
                               const CoastalSceneSegment& sc_ref) -> double {
        return raised ? compute_raised_ocean_scan_ratio(fv, ext_v, exclude_top, sc_ref)
                      : compute_ocean_scan_ratio(fv, ext_v, exclude_top, false);
    };

    bool logged_startup_land_conflict = false;
    auto rejects_as_startup_land = [&](const ImageView& frame, const CoastalSceneSegment& scene) {
        if (!startup_land_veto || !startup_onnx_coast_conflicts_with_land(frame, scene, ctx.mapper)) {
            return false;
        }
        if (!logged_startup_land_conflict) {
            detail::emit_info(ctx, "开局扫海：模型海面与同帧草地证据冲突，继续寻找海岸");
            logged_startup_land_conflict = true;
        }
        return true;
    };

    for (std::size_t stage_idx = 0; stage_idx < stage_specs.size(); ++stage_idx) {
        const auto& stage = stage_specs[stage_idx];
        const bool is_last_stage = (stage_idx + 1u == stage_specs.size());
        if (ctx.should_stop() || ctx.clock->now_s() >= deadline) {
            return false;
        }
        if (max_sweep_s > 0.0 && (ctx.clock->now_s() - scan_start_t) >= max_sweep_s) {
            break;
        }
        double stage_best_horizon_score = 0.0;
        int stage_best_horizon_step = 0;
        double stage_best_horizon_cx = 0.5;
        double stage_best_beach_cols = 0.0;
        int stage_best_beach_step = 0;
        double stage_best_beach_cx = 0.5;

        if (stage.raise_dy > 1e-3) {
            double rem = stage.raise_dy;
            while (rem > 1e-3 && !ctx.should_stop() && ctx.clock->now_s() < deadline) {
                const double seg = std::min(120.0, rem);
                (void)stick.drag_camera(0.0, -seg, 4, 0.015, false);
                raised_dy_total += seg;
                rem -= seg;
            }
            if (ctx.should_stop() || ctx.clock->now_s() >= deadline) {
                return false;
            }
            ctx.clock->sleep_s(0.06);
            if (auto pre = ctx.frames->capture(); pre.ok() && !pre.value.empty()) {
                const ImageView pfv = pre.value.view();
                const CoastalSceneSegment psc = segment_coastal_scene(pfv, seg_ai, ctx.mapper, true, resolve_patrol_beach_seg(ctx, seg_ai, true), false);
                const OceanSegmentResult& poc = psc.ocean;
                const ImageView p_deep_v =
                    psc.raw_deep_mask_small.empty() ? poc.mask_small.view() : psc.raw_deep_mask_small.view();
                const bool p_strong_tidal = psc.on_tidal_flat || (psc.tidal_ratio >= 0.35);
                Image pext = extend_ocean_with_surf(pfv, poc.mask_small.view(), psc.pier_mask_small.view());
                const ImageView p_scan_v = (raised && p_strong_tidal) ? p_deep_v : pext.view();
                const double pr = eval_scan_ratio(pfv, p_scan_v, stage.exclude_top, psc);
                if (!require_turn && pr >= immediate_min &&
                    (!p_strong_tidal || psc.raw_deep_ocean_ratio >= 0.08) &&
                    !rejects_as_startup_land(pfv, psc)) {
                    found = true;
                    locked_early = true;
                    best_ratio = pr;
                    locked_raw_ratio = poc.ocean_ratio;
                    locked_ext_mask = std::move(pext);
                    locked_raw_mask = poc.mask_small;
                    break;
                }
                if (raised && !require_turn) {
                    const detail::HorizonCoastCandidate phc =
                        detail::evaluate_horizon_coast_candidate(pfv, psc, ctx.mapper);
                    if (phc.has_horizon_ocean && phc.supported_ocean_cols >= 0.65 && phc.score >= 0.45) {
                        found = true;
                        locked_early = true;
                        locked_via_horizon = true;
                        best_ratio = std::max(pr, phc.horizon_ocean_ratio);
                        locked_horizon_cx = phc.ocean_center_x_norm;
                        locked_raw_ratio = poc.ocean_ratio;
                        locked_ext_mask = std::move(pext);
                        locked_raw_mask = poc.mask_small;
                        break;
                    }
                }
            } else {
                return false;
            }
        } else if (!raised && !require_turn) {
            if (auto pre0 = ctx.frames->capture(); pre0.ok() && !pre0.value.empty()) {
                const ImageView pfv = pre0.value.view();
                const CoastalSceneSegment psc = segment_coastal_scene(pfv, seg_ai, ctx.mapper, true, resolve_patrol_beach_seg(ctx, seg_ai, true), false);
                const OceanSegmentResult& poc = psc.ocean;
                const bool p_strong_tidal = psc.on_tidal_flat || (psc.tidal_ratio >= 0.35);
                Image pext = extend_ocean_with_surf(pfv, poc.mask_small.view(), psc.pier_mask_small.view());
                const double pr = eval_scan_ratio(pfv, pext.view(), stage.exclude_top, psc);
                if (pr >= immediate_min &&
                    (!p_strong_tidal || psc.raw_deep_ocean_ratio >= 0.08) &&
                    !rejects_as_startup_land(pfv, psc)) {
                    found = true;
                    locked_early = true;
                    best_ratio = pr;
                    locked_raw_ratio = poc.ocean_ratio;
                    locked_ext_mask = std::move(pext);
                    locked_raw_mask = poc.mask_small;
                    break;
                }
            }
        }

        double stage_best_ratio = 0.0;
        int stage_best_step = 0;
        int steps_done = 0;
        for (int step = 1; step <= total_steps; ++step) {
            if (ctx.should_stop() || ctx.clock->now_s() >= deadline) {
                break;
            }
            if (max_sweep_s > 0.0 && (ctx.clock->now_s() - scan_start_t) >= max_sweep_s) {
                break;
            }
            if (!stick.drag_camera(scan_sign * step_dx_used, 0.0, 4, 0.015, false)) {
                break;
            }
            net_yaw_dx += scan_sign * step_dx_used;
            nav::record_cam_drag_yaw(nav, scan_sign * step_dx_used);
            steps_done = step;
            ++horizontal_steps_done;
            ctx.clock->sleep_s(0.06);
            if (ctx.should_stop()) {
                return false;
            }
            auto cap = ctx.frames->capture();
            if (!cap.ok() || cap.value.empty()) {
                return false;
            }
            const ImageView fv = cap.value.view();
            const CoastalSceneSegment sc = segment_coastal_scene(fv, seg_ai, ctx.mapper, true, resolve_patrol_beach_seg(ctx, seg_ai, true), false);
            const OceanSegmentResult& oc = sc.ocean;
            const ImageView step_deep_v =
                sc.raw_deep_mask_small.empty() ? oc.mask_small.view() : sc.raw_deep_mask_small.view();
            const bool step_strong_tidal = sc.on_tidal_flat || (sc.tidal_ratio >= 0.35);
            Image ext = extend_ocean_with_surf(fv, oc.mask_small.view(), sc.pier_mask_small.view());
            const ImageView step_scan_v = (raised && step_strong_tidal) ? step_deep_v : ext.view();
            double oc_r = eval_scan_ratio(fv, step_scan_v, stage.exclude_top, sc);
            const bool step_allowed = (!require_turn || horizontal_steps_done >= 3);
            if (step_allowed && oc_r >= kSliverMin && rejects_as_startup_land(fv, sc)) {
                oc_r = 0.0;
            }
            if (step_allowed && oc_r > stage_best_ratio) {
                stage_best_ratio = oc_r;
                stage_best_step = step;
                locked_raw_ratio = oc.ocean_ratio;
                locked_ext_mask = std::move(ext);
                locked_raw_mask = oc.mask_small;
            }
            if (detail::scan_ocean_hit_allowed(require_turn, horizontal_steps_done, oc_r, immediate_min) &&
                (!step_strong_tidal || sc.raw_deep_ocean_ratio >= 0.08)) {
                locked_early = true;
                best_ratio = oc_r;
                locked_raw_ratio = oc.ocean_ratio;
                found = true;
                break;
            }
            if (raised && step_allowed) {
                const detail::HorizonCoastCandidate hc =
                    detail::evaluate_horizon_coast_candidate(fv, sc, ctx.mapper);
                if (hc.has_horizon_ocean && hc.score > stage_best_horizon_score) {
                    stage_best_horizon_score = hc.score;
                    stage_best_horizon_step = step;
                    stage_best_horizon_cx = hc.ocean_center_x_norm;
                }
                if (sc.inland_grass_ratio >= 0.35 && hc.has_open_beach_band &&
                    hc.open_beach_cols > stage_best_beach_cols) {
                    stage_best_beach_cols = hc.open_beach_cols;
                    stage_best_beach_step = step;
                    stage_best_beach_cx = hc.ocean_center_x_norm;
                }
                if (hc.has_horizon_ocean && hc.supported_ocean_cols >= 0.70 && hc.score >= 0.50) {
                    locked_early = true;
                    locked_via_horizon = true;
                    best_ratio = std::max(oc_r, hc.horizon_ocean_ratio);
                    locked_horizon_cx = hc.ocean_center_x_norm;
                    found = true;
                    break;
                }
            }
        }
        if (found) {
            break;
        }
        if (ctx.should_stop()) {
            return false;
        }
        auto rewind_to_step = [&](int target_step) -> bool {
            const int rewind_steps = compute_rewind_scan_steps(target_step, steps_done);
            for (int r = 0; r < rewind_steps && !ctx.should_stop() && ctx.clock->now_s() < deadline; ++r) {
                if (!stick.drag_camera(-scan_sign * step_dx_used, 0.0, 4, 0.015, false)) {
                    return false;
                }
                net_yaw_dx += -scan_sign * step_dx_used;
                nav::record_cam_drag_yaw(nav, -scan_sign * step_dx_used);
                ctx.clock->sleep_s(0.05);
            }
            return !ctx.should_stop();
        };
        if (stage_best_ratio >= kSliverMin && stage_best_step > 0 && steps_done > 0 &&
            (!require_turn || horizontal_steps_done >= 3)) {
            if (!rewind_to_step(stage_best_step)) {
                return false;
            }
            best_ratio = stage_best_ratio;
            found = true;
            break;
        }
        if (raised && stage_best_horizon_score > 0.0 && stage_best_horizon_step > 0 && steps_done > 0 &&
            (!require_turn || horizontal_steps_done >= 3)) {
            if (!rewind_to_step(stage_best_horizon_step)) {
                return false;
            }
            best_ratio = std::max(stage_best_ratio, stage_best_horizon_score * 0.10);
            locked_via_horizon = true;
            locked_horizon_cx = stage_best_horizon_cx;
            found = true;
            break;
        }
        if (raised && is_last_stage && stage_best_beach_cols >= 0.42 && stage_best_beach_step > 0 &&
            steps_done > 0 && (!require_turn || horizontal_steps_done >= 3)) {
            if (!rewind_to_step(stage_best_beach_step)) {
                return false;
            }
            locked_via_open_beach = true;
            locked_horizon_cx = stage_best_beach_cx;
            found = true;
            break;
        }
    }

    if (!found || ctx.should_stop()) {
        return false;
    }

    auto lock_side_from_masks = [&](const ImageView& ext_v, const ImageView& raw_v) {
        const OceanSide det_ext = detect_ocean_side(ext_v);
        if (det_ext != OceanSide::None) {
            out_side = det_ext;
            return;
        }
        const OceanSide det_raw = detect_ocean_side(raw_v);
        if (det_raw != OceanSide::None) {
            out_side = det_raw;
            return;
        }
        if (out_side == OceanSide::None) {
            out_side = (scan_sign > 0.0) ? OceanSide::Left : OceanSide::Right;
        }
    };

    if (raised) {
        // 地平线远海/宽沙滩方向若重心偏离中线（例如正前方有果树遮挡，海滩在偏左/偏右），压回俯视前轻拨居中避树。
        if ((locked_via_horizon || locked_via_open_beach) && std::abs(locked_horizon_cx - 0.5) >= 0.14 &&
            !ctx.should_stop() && ctx.clock->now_s() < deadline) {
            const double center_dx = std::clamp((locked_horizon_cx - 0.5) * 320.0, -90.0, 90.0);
            if (stick.drag_camera(center_dx, 0.0, 3, 0.014, false)) {
                net_yaw_dx += center_dx;
                nav::record_cam_drag_yaw(nav, center_dx);
            }
            ctx.clock->sleep_s(0.05);
        }
        // 平视锁定远海后先压回俯视，再守卫直行走出草地/浅沙滩贴近真深海并锁侧向；
        // 直行早停与到位校验严格采用纯深海 raw_deep_ocean_ratio（禁用白浪/浅滩补洞假锁），
        // 避免站在浅滩原地 0.1s 假成功并跳过后续地图返海。
        exit_guard.restore_pitch_now();
        if (ctx.should_stop()) {
            return false;
        }
        if (locked_via_horizon || locked_via_open_beach) {
            // 草地纵深锁定远海/大片沙滩后需要穿越草地与宽沙滩，分段直行（总上限 12s，带码头防踩与遇树绕避），
            // 仅在持续看到向海进展（草地下降或进入宽沙滩）时续走，避免无进展盲冲或撞树立刻掉头。
            const double horizon_walk_cap = (max_sweep_s > 0.0) ? 2.4 : 12.0;
            const double total_lim = std::min(horizon_walk_cap, std::max(0.0, deadline - ctx.clock->now_s()));
            const double walk_deadline = ctx.clock->now_s() + total_lim;
            double prev_grass = 1.0;
            if (auto pre_w = ctx.frames->capture(); pre_w.ok() && !pre_w.value.empty()) {
                prev_grass = segment_coastal_scene(pre_w.value.view(), seg_ai, ctx.mapper, true, resolve_patrol_beach_seg(ctx, seg_ai, true), false).inland_grass_ratio;
            }
            int tree_dodges = 0;
            double dodge_side_sign = (locked_horizon_cx < 0.5) ? -1.0 : 1.0;
            for (int seg_idx = 0; seg_idx < 3 && !ctx.should_stop(); ++seg_idx) {
                const double rem = std::max(0.0, walk_deadline - ctx.clock->now_s());
                if (rem <= 0.10) break;
                const double seg_lim = std::min(4.2, rem);
                const auto wr = walk_coastal_guarded(
                    ctx, stick, nav, -VirtualJoystick::kPi * 0.5, seg_lim,
                    OceanSide::None, desired_offset_px,
                    /*stop_on_ocean=*/true, /*stop_on_front_ocean=*/true,
                    /*stop_on_shore_lane=*/false, /*stop_if_ocean_lost=*/false,
                    0.075, 0.12, 3, nullptr, /*stop_on_pier=*/true, seg_ai, /*require_deep_ocean_stop=*/true);
                if (wr == GuardWalkStatus::Stopped) {
                    return false;
                }
                if (wr == GuardWalkStatus::Ocean) {
                    break;
                }
                if (wr == GuardWalkStatus::Pier) {
                    // 返海直行边缘碰见木码头禁区：小幅横移避开码头但不踩上甲板，立刻复检海面。
                    const double avoid_ang = (dodge_side_sign < 0.0) ? VirtualJoystick::kPi : 0.0;
                    const double avoid_rem = std::min(0.40, std::max(0.0, walk_deadline - ctx.clock->now_s()));
                    if (avoid_rem > 0.05) {
                        (void)walk_coastal_guarded(ctx, stick, nav, avoid_ang, avoid_rem,
                                                   OceanSide::None, desired_offset_px,
                                                   true, true, false, false, 0.075, 0.10, 3, nullptr,
                                                   /*stop_on_pier=*/true, seg_ai, true, 0.72);
                    }
                    break;
                }
                if (wr == GuardWalkStatus::Stalled && tree_dodges < 2 && !ctx.should_stop()) {
                    ++tree_dodges;
                    const double dodge_ang = (dodge_side_sign < 0.0) ? VirtualJoystick::kPi : 0.0;
                    dodge_side_sign = -dodge_side_sign;
                    const double dodge_rem = std::min(0.45, std::max(0.0, walk_deadline - ctx.clock->now_s()));
                    if (dodge_rem > 0.05) {
                        (void)walk_coastal_guarded(ctx, stick, nav, dodge_ang, dodge_rem,
                                                   OceanSide::None, desired_offset_px,
                                                   true, true, false, false, 0.075, 0.10, 3, nullptr,
                                                   /*stop_on_pier=*/true, seg_ai, true, 0.75);
                    }
                    if (!ctx.should_stop()) {
                        (void)stick.tap_slot("jump_button", 0.04, /*resume_move=*/false);
                    }
                    continue;
                }
                auto chk = ctx.frames->capture();
                if (!chk.ok() || chk.value.empty()) {
                    return false;
                }
                const CoastalSceneSegment chk_sc = segment_coastal_scene(chk.value.view(), seg_ai, ctx.mapper, true, resolve_patrol_beach_seg(ctx, seg_ai, true), false);
                if (chk_sc.raw_deep_ocean_ratio >= deep_confirm_min ||
                    chk_sc.ocean.ocean_ratio >= std::max(deep_confirm_min, 0.035)) {
                    break;
                }
                const bool on_sand_now = (chk_sc.beach_sand_ratio >= 0.35 && chk_sc.inland_grass_ratio < 0.35);
                const bool grass_dropped = (chk_sc.inland_grass_ratio + 0.08 <= prev_grass);
                prev_grass = std::min(prev_grass, chk_sc.inland_grass_ratio);
                if (!on_sand_now && !grass_dropped) {
                    break;
                }
            }
        } else {
            const double plain_walk_cap = (max_sweep_s > 0.0) ? 2.2 : 3.0;
            const double walk_lim = std::min(plain_walk_cap, std::max(0.0, deadline - ctx.clock->now_s()));
            bool abort_on_inland = true;
            if (auto pre_p = ctx.frames->capture(); pre_p.ok() && !pre_p.value.empty()) {
                const CoastalSceneSegment pre_psc = segment_coastal_scene(
                    pre_p.value.view(), seg_ai, ctx.mapper, true, resolve_patrol_beach_seg(ctx, seg_ai, true), false);
                if (pre_psc.inland_grass_ratio >= 0.22 || pre_psc.inland_snow_ratio >= 0.22) {
                    abort_on_inland = false;
                }
            }
            if ((!require_turn || horizontal_steps_done > 0) && walk_lim > 0.05) {
                const auto wr = walk_coastal_guarded(
                    ctx, stick, nav, -VirtualJoystick::kPi * 0.5, walk_lim,
                    OceanSide::None, desired_offset_px,
                    /*stop_on_ocean=*/true, /*stop_on_front_ocean=*/true,
                    /*stop_on_shore_lane=*/false, /*stop_if_ocean_lost=*/false,
                    0.075, 0.12, 3, nullptr, /*stop_on_pier=*/true, seg_ai,
                    /*require_deep_ocean_stop=*/true, 1.0, /*stop_on_inland_terrain=*/abort_on_inland);
                if (wr == GuardWalkStatus::Stopped) {
                    return false;
                }
            }
        }
        auto post = ctx.frames->capture();
        if (!post.ok() || post.value.empty()) {
            return false;
        }
        const ImageView pfv = post.value.view();
        const CoastalSceneSegment post_sc = segment_coastal_scene(pfv, seg_ai, ctx.mapper, true, resolve_patrol_beach_seg(ctx, seg_ai, true), false);
        const OceanSegmentResult& post_oc = post_sc.ocean;
        const ImageView deep_v =
            post_sc.raw_deep_mask_small.empty() ? post_oc.mask_small.view() : post_sc.raw_deep_mask_small.view();
        const Image post_ext = extend_ocean_with_surf(pfv, deep_v, post_sc.pier_mask_small.view());
        const Image deep_hud =
            petit::coastal::CoastalContourTracker::apply_mobile_hud_mask(deep_v, ctx.mapper);
        const Image ext_hud =
            petit::coastal::CoastalContourTracker::apply_mobile_hud_mask(post_ext.view(), ctx.mapper);
        const bool allow_seg_boost = (best_ratio >= 0.06 || locked_via_horizon || locked_via_open_beach);
        const ScanLockOceanValidity lock_val = evaluate_scan_lock_ocean_validity(
            deep_hud.view(), ext_hud.view(),
            post_sc.raw_deep_ocean_ratio, post_sc.ocean.ocean_ratio,
            post_sc.on_tidal_flat, post_sc.tidal_ratio,
            post_sc.beach_sand_ratio, post_sc.inland_grass_ratio, post_sc.inland_snow_ratio,
            deep_confirm_min, allow_seg_boost);
        if (!lock_val.valid || rejects_as_startup_land(pfv, post_sc)) {
            return false;
        }
        if (lock_val.confirmed_side != OceanSide::None) {
            out_side = lock_val.confirmed_side;
        } else {
            lock_side_from_masks(ext_hud.view(), deep_hud.view());
        }
        return true;
    }

    // 俯视模式下必须同时见到真实深海占比 (>=0.05) 才免走直接锁定，防止浅滩边角薄浪假锁导致反复原地空转。
    if (locked_early && best_ratio >= 0.14 && locked_raw_ratio >= 0.05) {
        lock_side_from_masks(locked_ext_mask.view(), locked_raw_mask.view());
        return true;
    }

    const double approach_s = std::min(locked_early ? 2.4 : 3.0, std::max(0.0, deadline - ctx.clock->now_s()));
    if (approach_s > 0.05) {
        bool abort_on_inland = true;
        if (auto pre_a = ctx.frames->capture(); pre_a.ok() && !pre_a.value.empty()) {
            const CoastalSceneSegment pre_asc = segment_coastal_scene(
                pre_a.value.view(), seg_ai, ctx.mapper, true, resolve_patrol_beach_seg(ctx, seg_ai, true), false);
            if (pre_asc.inland_grass_ratio >= 0.22 || pre_asc.inland_snow_ratio >= 0.22) {
                abort_on_inland = false;
            }
        }
        const auto wr = walk_coastal_guarded(
            ctx, stick, nav, -VirtualJoystick::kPi * 0.5, approach_s,
            OceanSide::None, desired_offset_px,
            /*stop_on_ocean=*/true, /*stop_on_front_ocean=*/true,
            /*stop_on_shore_lane=*/false, /*stop_if_ocean_lost=*/false,
            0.075, 0.12, 3, nullptr, /*stop_on_pier=*/true, seg_ai,
            /*require_deep_ocean_stop=*/false, 1.0, /*stop_on_inland_terrain=*/abort_on_inland);
        if (wr == GuardWalkStatus::Stopped) {
            return false;
        }
    }
    if (auto post = ctx.frames->capture(); post.ok() && !post.value.empty()) {
        const ImageView pfv = post.value.view();
        const CoastalSceneSegment post_sc = segment_coastal_scene(pfv, seg_ai, ctx.mapper, true, resolve_patrol_beach_seg(ctx, seg_ai, true), false);
        const OceanSegmentResult& post_oc = post_sc.ocean;
        const Image post_ext = extend_ocean_with_surf(pfv, post_oc.mask_small.view(), post_sc.pier_mask_small.view());
        const double post_r = compute_ocean_scan_ratio(pfv, post_ext.view(), 0.0, false);
        if ((post_oc.ocean_ratio >= 0.035 || (post_oc.ocean_ratio >= 0.02 && post_r >= 0.08)) &&
            !rejects_as_startup_land(pfv, post_sc)) {
            lock_side_from_masks(post_ext.view(), post_oc.mask_small.view());
            return true;
        }
    }
    // 俯视前走后仍未见真实深海，返回 false 交由外层立刻切至「平视 360° 扫海」脱困，禁止假锁死循环。
    return false;
}

// 斜前绕木码头状态机：
// - 阶段 0（下坡脱困）：若进入时脚下（含 y=396..540 脚底中线区）已踩上木坡道（initial_near_feet_px >= 12000），
//   先沿「后+内陆」斜退下坡至脚前 < 4000 且脚底中线 < 2500 再绕行。
// - 阶段 1（绕障）：严禁因距离近而停前；侧隙 < 70px（或内陆偏行中 < 79px）走「前+内陆」斜向预留伞边安全裕量，
//   仅在真实移动（mot >= 1.35）且内陆侧行时按 dt * (0.7 if forward else 1.0) 累计 inland_moved_s；
//   仅当仍在内陆侧行、inland_moved_s >= max_blind_inland_s 且 ocean_ratio < 0.03 时中止并带 stop_on_pier 斜退归岸。
// - 阶段 2（归岸移交）：只要 is_pier_in_side_front(p_st) 为真强制纯直行禁止过早切海；一旦清离脚侧前方立即斜前向海贴岸，
//   码头退出视野或甩至屏底后方（top_y >= 380）时即叠加 extend_ocean_with_surf，满足交回条件即返回主巡海；
//   已过桥后严禁倒车（back_seaward_angle）退回刚绕过的木码头坡道口。
// R77：直接从纯深海二值掩膜（raw_deep_mask_small）提取靠近角色一侧的实时深海分界线切向角（度）。
// 返回值 > 0 表示深海线在前方往右弯（镜头需右转），< 0 表示往左弯（镜头需左转）；彻底脱离白浪/浅水干扰。
std::optional<double> compute_deep_sea_line_bearing_deg(const ImageView& raw_deep_mask,
                                                        OceanSide side) {
    if (raw_deep_mask.empty() || raw_deep_mask.channels() != 1 || side == OceanSide::None) {
        return std::nullopt;
    }
    const int w = raw_deep_mask.width();
    const int h = raw_deep_mask.height();
    if (w < 16 || h < 16) {
        return std::nullopt;
    }
    const int y_top = std::clamp(static_cast<int>(h * 0.18), 0, h - 1);
    const int y_mid = std::clamp(static_cast<int>(h * 0.38), y_top + 1, h - 1);
    const int y_bot = std::clamp(static_cast<int>(h * 0.62), y_mid + 1, h - 1);

    double far_x_sum = 0.0, far_y_sum = 0.0;
    int far_cnt = 0;
    double near_x_sum = 0.0, near_y_sum = 0.0;
    int near_cnt = 0;

    for (int y = y_top; y <= y_bot; ++y) {
        const std::uint8_t* row = raw_deep_mask.row(y);
        int run = 0;
        int edge_x = -1;
        if (side == OceanSide::Left) {
            for (int x = 0; x < w; ++x) {
                if (row[x] != 0) {
                    ++run;
                    if (run >= 4) {
                        edge_x = x;
                    }
                } else {
                    run = 0;
                }
            }
        } else {
            for (int x = w - 1; x >= 0; --x) {
                if (row[x] != 0) {
                    ++run;
                    if (run >= 4) {
                        edge_x = x;
                    }
                } else {
                    run = 0;
                }
            }
        }
        if (edge_x < 0) continue;
        if (y < y_mid) {
            far_x_sum += static_cast<double>(edge_x);
            far_y_sum += static_cast<double>(y);
            ++far_cnt;
        } else {
            near_x_sum += static_cast<double>(edge_x);
            near_y_sum += static_cast<double>(y);
            ++near_cnt;
        }
    }
    if (far_cnt < 4 || near_cnt < 4) {
        return std::nullopt;
    }
    const double fx = far_x_sum / static_cast<double>(far_cnt);
    const double fy = far_y_sum / static_cast<double>(far_cnt);
    const double nx = near_x_sum / static_cast<double>(near_cnt);
    const double ny = near_y_sum / static_cast<double>(near_cnt);
    const double dy = ny - fy;
    if (dy < 2.0) {
        return std::nullopt;
    }
    const double dx = fx - nx;
    const double deg = std::atan2(dx, dy) * (180.0 / 3.14159265358979323846);
    return std::clamp(deg, -85.0, 85.0);
}

// R60：纯代码亮度梯度纹理门限（零额外 ONNX 模型）——剔除 coastal_seg.onnx 在夕阳/湿沙滩上产生的低纹理光滑误报，
// 保留具备木板缝/立柱/边缘高梯度纹理的真实木码头与木栈道；受热更新 PierBypassTuningConfig 实时控制。
void filter_pier_mask_by_texture(const ImageView& frame_bgr,
                                 CoastalSceneSegment& sc,
                                 const PierBypassTuningConfig& tuning) {
    if (!tuning.texture_filter_enabled || !sc.used_coastal_seg_onnx ||
        frame_bgr.empty() || frame_bgr.channels() < 3 ||
        sc.pier_mask_small.empty() || sc.pier_mask_small.channels() != 1) {
        return;
    }
    const int mw = sc.pier_mask_small.width();
    const int mh = sc.pier_mask_small.height();
    if (mw < 4 || mh < 4) {
        return;
    }
    const int fw = frame_bgr.width();
    const int fh = frame_bgr.height();
    const int n = mw * mh;

    // 快速检查是否存在非零码头像素，无则零开销返回。
    bool has_any = false;
    for (int y = 0; y < mh && !has_any; ++y) {
        const std::uint8_t* mrow = sc.pier_mask_small.row(y);
        for (int x = 0; x < mw; ++x) {
            if (mrow[x] != 0) {
                has_any = true;
                break;
            }
        }
    }
    if (!has_any) {
        return;
    }

    // 1) 采样与 pier_mask_small 等尺寸的亮度图与海浪白沫/蓝绿水色掩码（320x180），仅耗时 ~0.15ms。
    //    R61：剔除白沫/水色 5x5 邻域假梯度——实测白沫湿沙 clean_g10 跌至 0.068~0.097，而真木码头斜坡/甲板稳居 0.154~0.262。
    std::vector<std::uint8_t> gray(static_cast<std::size_t>(n), 0);
    std::vector<std::uint8_t> bad_raw(static_cast<std::size_t>(n), 0);
    for (int y = 0; y < mh; ++y) {
        const int sy = std::clamp((y * fh) / mh, 0, fh - 1);
        const std::uint8_t* frow = frame_bgr.row(sy);
        const int ch = frame_bgr.channels();
        std::uint8_t* grow = gray.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(mw);
        std::uint8_t* brow = bad_raw.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(mw);
        for (int x = 0; x < mw; ++x) {
            const int sx = std::clamp((x * fw) / mw, 0, fw - 1);
            const std::uint8_t* p = frow + static_cast<std::size_t>(sx) * static_cast<std::size_t>(ch);
            const int b = static_cast<int>(p[0]);
            const int g = static_cast<int>(p[1]);
            const int r = static_cast<int>(p[2]);
            grow[x] = static_cast<std::uint8_t>((29 * b + 150 * g + 77 * r) >> 8);
            const int cmax = std::max(r, std::max(g, b));
            const int cmin = std::min(r, std::min(g, b));
            const bool is_foam = (cmin >= 150 && (cmax - cmin) <= 55);
            // R73：夜晚冷蓝灰木板实测 RGB=[83,90,98](B-R≈15)，严禁再用 B>R+6 把整块夜晚木码头误杀成水面清零；
            // 仅高蓝色差/青绿色差的真实海水才标记为 is_water。
            const bool is_water = (b > r + 28) || (g > r + 22 && b > r + 14);
            brow[x] = (is_foam || is_water) ? 1 : 0;
        }
    }
    // 可分离 5x5 膨胀（水平 r=2 + 垂直 r=2），屏蔽白沫/水岸边缘的高对比度假梯度。
    std::vector<std::uint8_t> bad_h(static_cast<std::size_t>(n), 0);
    for (int y = 0; y < mh; ++y) {
        const std::uint8_t* src = bad_raw.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(mw);
        std::uint8_t* dst = bad_h.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(mw);
        for (int x = 0; x < mw; ++x) {
            const int x0 = std::max(0, x - 2);
            const int x1 = std::min(mw - 1, x + 2);
            std::uint8_t v = 0;
            for (int xx = x0; xx <= x1; ++xx) {
                if (src[xx] != 0) {
                    v = 1;
                    break;
                }
            }
            dst[x] = v;
        }
    }
    std::vector<std::uint8_t> bad_dil(static_cast<std::size_t>(n), 0);
    for (int y = 0; y < mh; ++y) {
        const int y0 = std::max(0, y - 2);
        const int y1 = std::min(mh - 1, y + 2);
        std::uint8_t* dst = bad_dil.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(mw);
        for (int x = 0; x < mw; ++x) {
            std::uint8_t v = 0;
            for (int yy = y0; yy <= y1; ++yy) {
                if (bad_h[static_cast<std::size_t>(yy) * static_cast<std::size_t>(mw) + static_cast<std::size_t>(x)] != 0) {
                    v = 1;
                    break;
                }
            }
            dst[x] = v;
        }
    }

    // 2) 计算 4-连通域内高梯度像素（|dx| + |dy| >= texture_grad_thr）占比与 720p 面积。
    const double area_scale_720 = (1280.0 / static_cast<double>(mw)) * (720.0 / static_cast<double>(mh));
    const int grad_thr = std::clamp(tuning.texture_grad_thr, 2, 60);
    const double min_grad_ratio = std::clamp(tuning.texture_min_grad_ratio, 0.0, 0.80);
    const double min_area_720 = static_cast<double>(std::clamp(tuning.texture_min_comp_area_720, 500, 30000));

    std::vector<std::uint8_t> visited(static_cast<std::size_t>(n), 0);
    std::vector<int> queue;
    std::vector<int> comp;
    queue.reserve(1024);
    comp.reserve(1024);

    for (int y = 0; y < mh; ++y) {
        for (int x = 0; x < mw; ++x) {
            const int idx0 = y * mw + x;
            if (visited[static_cast<std::size_t>(idx0)] != 0 || sc.pier_mask_small.row(y)[x] == 0) {
                continue;
            }
            queue.clear();
            comp.clear();
            visited[static_cast<std::size_t>(idx0)] = 1;
            queue.push_back(idx0);
            int high_grad_px = 0;
            for (std::size_t qi = 0; qi < queue.size(); ++qi) {
                const int idx = queue[qi];
                comp.push_back(idx);
                const int cy = idx / mw;
                const int cx = idx % mw;
                const int g_val = static_cast<int>(gray[static_cast<std::size_t>(idx)]);
                const int dx = (cx > 0) ? std::abs(g_val - static_cast<int>(gray[static_cast<std::size_t>(idx - 1)])) : 0;
                const int dy = (cy > 0) ? std::abs(g_val - static_cast<int>(gray[static_cast<std::size_t>(idx - mw)])) : 0;
                if (bad_dil[static_cast<std::size_t>(idx)] == 0 && (dx + dy >= grad_thr)) {
                    ++high_grad_px;
                }
                constexpr int kDx[4] = {-1, 1, 0, 0};
                constexpr int kDy[4] = {0, 0, -1, 1};
                for (int d = 0; d < 4; ++d) {
                    const int nx = cx + kDx[d];
                    const int ny = cy + kDy[d];
                    if (nx < 0 || nx >= mw || ny < 0 || ny >= mh) continue;
                    const int nidx = ny * mw + nx;
                    if (visited[static_cast<std::size_t>(nidx)] == 0 && sc.pier_mask_small.row(ny)[nx] != 0) {
                        visited[static_cast<std::size_t>(nidx)] = 1;
                        queue.push_back(nidx);
                    }
                }
            }
            const double comp_area_720 = static_cast<double>(comp.size()) * area_scale_720;
            const double grad_ratio = comp.empty() ? 0.0 : (static_cast<double>(high_grad_px) / static_cast<double>(comp.size()));
            if (comp_area_720 < min_area_720 || grad_ratio < min_grad_ratio) {
                for (int idx : comp) {
                    sc.pier_mask_small.row(idx / mw)[idx % mw] = 0;
                }
            }
        }
    }
}

bool bypass_pier_obstacle(TaskContext& ctx,
                          VirtualJoystick& stick,
                          nav::NavSession& nav,
                          OceanSide side,
                          double desired_offset_px,
                          double deadline,
                          int initial_near_feet_px = 0,
                          const CoastalSegmenterAI* seg_ai = nullptr,
                          bool continuous_sprint_active = false,
                          bool* out_hit_inland_boundary = nullptr,
                          RuntimeShotThrottle* shot_throttle = nullptr,
                          const PierBypassTuningConfig* tuning_opt = nullptr) {
    const PierBypassTuningConfig tuning = (tuning_opt != nullptr) ? *tuning_opt : PierBypassTuningConfig{};
    if (out_hit_inland_boundary != nullptr) {
        *out_hit_inland_boundary = false;
    }
    if (side == OceanSide::None || ctx.should_stop() || ctx.clock->now_s() >= deadline) {
        return false;
    }
    // 运行期过桥/绕码头观测点（纯日志发射，受节流窗限频，绝不阻塞或改变绕行控制律）。
    const char* pier_side_tag = (side == OceanSide::Left) ? "left"
                              : ((side == OceanSide::Right) ? "right" : "none");
    (void)emit_pier_bypass_shot(ctx, "bypass_enter", pier_side_tag, initial_near_feet_px, shot_throttle);

    struct StickReleaseGuard {
        VirtualJoystick& stick_ref;
        ~StickReleaseGuard() noexcept { stick_ref.release_move(); }
    } exit_guard{stick};

    if (continuous_sprint_active && !ctx.should_stop()) {
        // 进入木码头绕行前先松杆并等待足够帧间间隔以可靠退出疾跑态，防止高移速斜推冲穿沙滩走廊。
        stick.release_move(TouchReleaseReason::Interact);
        stick.set_sprinting_state(false);
        ctx.clock->sleep_s(0.12);
        if (ctx.should_stop() || ctx.clock->now_s() >= deadline) {
            return false;
        }
    }

    const double fwd_angle = -VirtualJoystick::kPi * 0.5;
    const double fwd_inland_angle = (side == OceanSide::Left)
                                        ? (-VirtualJoystick::kPi * 0.25)
                                        : (-VirtualJoystick::kPi * 0.75);
    const double fwd_seaward_angle = (side == OceanSide::Left)
                                         ? (-VirtualJoystick::kPi * 0.75)
                                         : (-VirtualJoystick::kPi * 0.25);
    const double back_inland_angle = (side == OceanSide::Left)
                                         ? (VirtualJoystick::kPi * 0.25)
                                         : (VirtualJoystick::kPi * 0.75);
    const double back_seaward_angle = (side == OceanSide::Left)
                                          ? (VirtualJoystick::kPi * 0.75)
                                          : (VirtualJoystick::kPi * 0.25);

    constexpr double kA11yStepS = 0.14;
    constexpr double kMultiHoldS = 0.18;
    const double inland_cam_sign = (side == OceanSide::Left) ? 1.0 : -1.0;
    double cam_bias_dx = 0.0;

    // 多指模式下持续推杆不抬指 + 并发轻柔微调镜头朝向绕行方向；单指模式降级短步滑动。
    auto advance_bypass_step = [&](double move_angle, double desired_cam_delta, double move_mag = 1.0) {
        const double mag = std::clamp(move_mag, 0.35, 1.0);
        if (stick.is_multitouch()) {
            (void)stick.push(move_angle, mag);
            double slept_s = 0.0;
            if (std::abs(desired_cam_delta) >= 1.0) {
                const double next_bias = std::clamp(cam_bias_dx + desired_cam_delta, -55.0, 55.0);
                const double actual_dx = next_bias - cam_bias_dx;
                if (std::abs(actual_dx) >= 2.0) {
                    const double ct0 = ctx.clock->now_s();
                    (void)stick.drag_camera(actual_dx, 0.0, 3, 0.010, /*resume_move=*/true);
                    nav::record_cam_drag_yaw(nav, actual_dx);
                    cam_bias_dx = next_bias;
                    slept_s = std::max(0.0, ctx.clock->now_s() - ct0);
                }
            }
            const double rem = std::max(0.02, kMultiHoldS - slept_s);
            if (!ctx.should_stop()) {
                ctx.clock->sleep_s(rem);
            }
            nav::record_kinematic_step(nav, move_angle, mag, kMultiHoldS);
        } else {
            (void)stick.step_move(move_angle, mag, kA11yStepS, /*release_after=*/false);
            nav::record_kinematic_step(nav, move_angle, mag, kA11yStepS);
        }
    };

    // 阶段 0：已踩上木码头坡道/甲板时先斜退下坡直至脚底离开码头，防止在侧沿台阶处卡死。
    if (initial_near_feet_px >= 12000) {
        detail::emit_info(ctx, "检测到已踩上木码头坡道（脚下像素 " +
                                   std::to_string(initial_near_feet_px / 1000) +
                                   "k），先斜退下坡再沿内陆走廊绕行……");
        const double back_deadline = std::min(deadline, ctx.clock->now_s() + 1.4);
        int back_stalls = 0;
        Image prev_b;
        while (!ctx.should_stop() && ctx.clock->now_s() < back_deadline) {
            advance_bypass_step(back_inland_angle, 0.0);
            // 码头甲板到沙滩是台阶落差，超过行走能登上的高度，只会沿墙滑动。
            // 实测从出生点脱困光靠斜退+沿内陆走廊要 4 分钟；边推边跳能直接上岸。
            (void)stick.tap_slot("jump_button", 0.04);
            auto cap_b = ctx.frames->capture();
            if (!cap_b.ok() || cap_b.value.empty()) {
                return false;
            }
            const ImageView bv = cap_b.value.view();
            CoastalSceneSegment sc_b = segment_coastal_scene(bv, seg_ai, ctx.mapper, true, resolve_patrol_beach_seg(ctx, seg_ai, true), false);
            filter_pier_mask_by_texture(bv, sc_b, tuning);
            const PierObstacleState pst_b = analyze_pier_obstacle(sc_b.pier_mask_small.view());
            if (pst_b.near_feet_px < 4000 && pst_b.under_feet_px < 2500) {
                break;
            }
            if (!prev_b.empty()) {
                if (symmetric_bypass_scene_motion(prev_b.view(), bv, side, sc_b.ocean.mask_small.view()) < 1.1) {
                    if (++back_stalls >= 3) {
                        break;
                    }
                } else {
                    back_stalls = 0;
                }
            }
            prev_b = std::move(cap_b.value);
        }
        if (!stick.is_multitouch()) {
            stick.release_move();
        }
        if (ctx.should_stop() || ctx.clock->now_s() >= deadline) {
            return false;
        }
    } else if (initial_near_feet_px >= 2500) {
        const double graze_s = std::min(0.28, std::max(0.0, deadline - ctx.clock->now_s()));
        if (graze_s > 0.05) {
            (void)stick.step_move(back_inland_angle, 1.0, graze_s, /*release_after=*/!stick.is_multitouch());
            nav::record_kinematic_step(nav, back_inland_angle, 1.0, graze_s);
        }
        if (ctx.should_stop() || ctx.clock->now_s() >= deadline) {
            return false;
        }
    }

    // R58/R60：常规小码头与宽大码头 Phase 1 预算由热更新 PierBypassTuningConfig 控制。
    const double phase1_start = ctx.clock->now_s();
    double phase1_deadline = std::min(deadline, phase1_start + tuning.phase1_deadline_s);

    bool shifting_inland = false;
    bool prev_shifting_inland = false;
    bool prev_moving_forward = true;
    bool seen_pier_beside = false;
    bool saw_wide_pier = (initial_near_feet_px >= 12000);
    double forward_s = 0.0;
    double inland_moved_s = 0.0;
    int stall_cnt = 0;
    double phase1_no_motion_s = 0.0;
    bool phase1_stall_reseated = false;
    int phase1_idle_joy_streak = 0;
    int phase1_idle_joy_reseats = 0;
    ShoreFeatures phase1_anchor_feat{};
    double phase1_anchor_t = -1.0;
    bool cleared_pier = false;
    int clear_pier_streak = 0;
    int phase1_step_count = 0;
    int pure_inland_stall_escape_steps = 0;
    int inland_wall_streak = 0;
    Image prev_f;
    Image handoff_seed_frame;
    double prev_t = ctx.clock->now_s();
    double last_move_angle = fwd_angle;
    double last_step_mag = 1.0;

    auto abort_backoff = [&](bool hit_inland_boundary) -> bool {
        if (hit_inland_boundary && out_hit_inland_boundary != nullptr) {
            *out_hit_inland_boundary = true;
        }
        stick.release_move();
        detail::emit_warn(ctx, hit_inland_boundary
                                   ? "木码头绕行触及内陆草地/雪地边界立即早停，执行带码头保护的斜退归岸……"
                                   : "木码头绕行深入内陆或受阻中止，执行带码头保护的斜退归岸……");
        const double ret_dur = std::min(std::clamp(inland_moved_s * 1.15 + 0.30, 0.55, 2.4),
                                        std::max(0.0, deadline - ctx.clock->now_s()));
        if (ret_dur > 0.05 && !ctx.should_stop()) {
            (void)walk_coastal_guarded(ctx, stick, nav, back_seaward_angle, ret_dur, side, desired_offset_px,
                                       /*stop_on_ocean=*/false, /*stop_on_front_ocean=*/true,
                                       /*stop_on_shore_lane=*/true, /*stop_if_ocean_lost=*/false,
                                       /*min_ocean_ratio=*/0.075, /*step_s=*/0.12,
                                       /*stall_confirm_ticks=*/3, /*out_elapsed_s=*/nullptr,
                                       /*stop_on_pier=*/true, seg_ai);
        }
        return false;
    };

    const double base_blind_inland_s = (initial_near_feet_px >= 12000) ? 4.2 : 2.4;

    while (!ctx.should_stop() && ctx.clock->now_s() < phase1_deadline) {
        auto cap = ctx.frames->capture();
        if (!cap.ok() || cap.value.empty()) {
            return false;
        }
        const ImageView fv = cap.value.view();
        const double now_t = ctx.clock->now_s();
        const double dt = std::clamp(now_t - prev_t, 0.0, 0.5);

        CoastalSceneSegment sc = segment_coastal_scene(fv, seg_ai, ctx.mapper, true, resolve_patrol_beach_seg(ctx, seg_ai, true), false);
        // R80：已确认进入真实木码头绕行后，不再用严格纹理梯度过滤挖空平滑木斜坡，避免单帧闪丢导致假报清桥。
        const OceanSegmentResult& oc = sc.ocean;
        const PierObstacleState p_st = analyze_pier_obstacle(sc.pier_mask_small.view());

        if (!prev_f.empty()) {
            // 1) 绕码头阶段实时视觉空圈检测：若推杆已发但左摇杆仍呈空心圆盘，2 拍即抬镜头指并重按左摇杆自愈。
            if (ctx.mapper != nullptr && stick.is_multitouch() && stick.is_move_held() &&
                VirtualJoystick::is_hud_joystick_idle(fv, *ctx.mapper, stick.calibrated_center())) {
                if (++phase1_idle_joy_streak >= 2) {
                    phase1_idle_joy_streak = 0;
                    if (phase1_idle_joy_reseats < 2) {
                        detail::emit_warn(ctx, "木码头绕行期间检出左摇杆空圈未推起，立即重按左摇杆自愈……");
                        stick.release_camera(TouchReleaseReason::Interact);
                        (void)stick.reseat(last_move_angle, last_step_mag, 0.06);
                        ++phase1_idle_joy_reseats;
                        prev_f = {};
                        prev_t = ctx.clock->now_s();
                        continue;
                    }
                    return abort_backoff(/*hit_inland_boundary=*/false);
                }
            } else {
                phase1_idle_joy_streak = 0;
            }

            const Image surf_mot = (oc.ocean_ratio >= 0.02)
                                       ? extend_ocean_with_surf(fv, oc.mask_small.view(), sc.pier_mask_small.view())
                                       : Image{};
            const ImageView mot_water_v = surf_mot.empty() ? oc.mask_small.view() : surf_mot.view();
            const double mot = symmetric_bypass_scene_motion(prev_f.view(), fv, side, mot_water_v);
            if (prev_moving_forward && mot >= 1.25) {
                forward_s += dt;
            }
            if (prev_shifting_inland && mot >= 1.35) {
                inland_moved_s += dt * (prev_moving_forward ? 0.7 : 1.0);
            }
            if (mot < 1.25) {
                ++stall_cnt;
                phase1_no_motion_s += dt;
            } else {
                stall_cnt = 0;
                phase1_no_motion_s = std::max(0.0, phase1_no_motion_s - dt * 0.5);
            }

            // 2) 绕桥期间 4-DOF 静态地标驻留锚点复核：即使浪花拉高帧差，只要 >=2.0s 内地标位移 <=28px 立即识别卡滞。
            if (phase1_anchor_t < 0.0) {
                phase1_anchor_feat = extract_shore_features(fv, mot_water_v);
                phase1_anchor_t = now_t;
            } else if ((now_t - phase1_anchor_t) >= 2.0) {
                ShoreFeatures cur_feat = extract_shore_features(fv, mot_water_v);
                const ShoreMatchResult sm = match_shore_progress(phase1_anchor_feat, cur_feat);
                if (sm.matched && std::hypot(sm.dx_1280, sm.dy_1280) <= 28.0) {
                    phase1_no_motion_s = std::max(phase1_no_motion_s, now_t - phase1_anchor_t);
                    stall_cnt = std::max(stall_cnt, 6);
                } else if (sm.matched && std::hypot(sm.dx_1280, sm.dy_1280) >= 48.0) {
                    phase1_anchor_feat = std::move(cur_feat);
                    phase1_anchor_t = now_t;
                    phase1_no_motion_s = 0.0;
                    phase1_stall_reseated = false;
                } else if ((now_t - phase1_anchor_t) >= 3.2) {
                    phase1_anchor_feat = std::move(cur_feat);
                    phase1_anchor_t = now_t;
                }
            }
        }

        if (p_st.total_px >= 3500) {
            if (p_st.total_px >= 18000 || p_st.ahead_px >= 18000 || p_st.near_feet_px >= 10000) {
                saw_wide_pier = true;
                phase1_deadline = std::min(deadline, std::max(phase1_deadline, phase1_start + tuning.phase1_wide_deadline_s));
            }
            if (p_st.pier_bottom_y_720.value_or(0.0) >= 290.0) {
                seen_pier_beside = true;
            }
        }

        // R56/R60/r117：实时草地/雪地内陆边界守护。
        // 深度内陆 (>=40%) 立即早停；仅擦边 (<40%) 时禁止继续向内陆偏移，改沿沙滩-草地交界线纯前推绕过木码头，
        // 连续 4 拍受阻或草/雪 >=32% 才安全早停，避免绕桥刚擦草边就 180° 掉头折返。
        const bool deep_inland_wall =
            (sc.inland_grass_ratio >= 0.40 || sc.inland_snow_ratio >= 0.40);
        const bool hard_inland_wall =
            (sc.inland_grass_ratio >= tuning.inland_grass_abort || sc.inland_snow_ratio >= tuning.inland_snow_abort) ||
            (sc.beach_sand_ratio < tuning.inland_sand_floor && !sc.on_tidal_flat &&
             (sc.inland_grass_ratio >= tuning.inland_low_sand_grass_abort ||
              sc.inland_snow_ratio >= tuning.inland_low_sand_snow_abort));
        const bool terrain_edge_hit =
            hard_inland_wall ||
            ((prev_shifting_inland || oc.ocean_ratio < 0.04) &&
             detail::should_abort_inland_bypass_for_terrain(fv, sc, oc.ocean_ratio, /*blind_bridge_mode=*/true));
        bool hug_grass_edge = false;
        if (deep_inland_wall) {
            return abort_backoff(/*hit_inland_boundary=*/true);
        }
        if (terrain_edge_hit) {
            ++inland_wall_streak;
            hug_grass_edge = true;
            if (inland_wall_streak >= 4 &&
                (stall_cnt >= 2 || phase1_no_motion_s >= 1.0 ||
                 sc.inland_grass_ratio >= 0.32 || sc.inland_snow_ratio >= 0.32)) {
                return abort_backoff(/*hit_inland_boundary=*/true);
            }
        } else {
            inland_wall_streak = 0;
        }

        // R58/R60：限制盲区向内陆绕行预算：常规小码头 <=2.8s；宽大码头放宽至 tuning.phase1_wide_blind_s 以支持一次性绕过。
        const double max_blind_inland_s =
            (saw_wide_pier && (sc.beach_sand_ratio >= 0.10 || p_st.total_px >= 12000))
                ? tuning.phase1_wide_blind_s
                : ((p_st.total_px >= 3500 || saw_wide_pier) ? 2.8 : std::min(base_blind_inland_s, 2.2));

        // 绕桥原地停滞自愈：先重按左摇杆并尝试沿后内陆斜退脱离斜坡夹角（R74：斜坡向内陆深探时延长斜退滑出，不立刻正横顶回侧壁）。
        if ((stall_cnt >= 4 || phase1_no_motion_s >= 1.2) && !phase1_stall_reseated && stick.is_multitouch()) {
            const double cur_clr =
                (side == OceanSide::Left && p_st.pier_right_x_720.has_value())
                    ? (640.0 - *p_st.pier_right_x_720)
                    : ((side == OceanSide::Right && p_st.pier_left_x_720.has_value())
                           ? (*p_st.pier_left_x_720 - 640.0)
                           : 999.0);
            const bool deep_ramp_pocket = (cur_clr <= -120.0);
            detail::emit_warn(ctx, deep_ramp_pocket
                                       ? "木码头绕行停滞且斜坡深探内陆（V形夹角），重按左摇杆并沿后内陆斜退滑出斜坡尖端……"
                                       : "木码头绕行停滞（1.2s 无有效位移），先原位重按左摇杆并后内陆侧移绕开近岸障碍……");
            stick.release_camera(TouchReleaseReason::Interact);
            (void)stick.reseat(last_move_angle, last_step_mag, 0.06);
            if ((saw_wide_pier || p_st.total_px >= 12000) && (phase1_no_motion_s >= 1.2 || stall_cnt >= 4)) {
                // R104：严禁绕桥停滞自愈把角色推入草地/雪地（之前 blind_bridge_terrain_guard=true 放宽到 85% 导致推入 grass=44% 触发 70s 拜访复位）。
                if (sc.inland_grass_ratio >= 0.16 || sc.inland_snow_ratio >= 0.22) {
                    detail::emit_warn(ctx, "木码头绕行停滞时已邻近草/雪边界，禁止继续内陆侧移，直接安全早停归岸……");
                    if (out_hit_inland_boundary != nullptr) *out_hit_inland_boundary = true;
                    break;
                }
                double dodge_back_s = 0.0;
                const double back_dur = deep_ramp_pocket ? 0.90 : 0.55;
                const auto dodge_back_st = walk_coastal_guarded(
                    ctx, stick, nav, back_inland_angle, back_dur, side, desired_offset_px,
                    /*stop_on_ocean=*/false, /*stop_on_front_ocean=*/false,
                    /*stop_on_shore_lane=*/false, /*stop_if_ocean_lost=*/false,
                    /*min_ocean_ratio=*/0.0, /*step_s=*/0.10, /*stall_confirm_ticks=*/3,
                    /*out_elapsed_s=*/&dodge_back_s, /*stop_on_pier=*/false, seg_ai,
                    /*allow_pier_exit=*/false, /*move_mag=*/0.88,
                    /*stop_on_inland_terrain=*/true, /*blind_bridge_terrain_guard=*/false);
                inland_moved_s += dodge_back_s * 0.70;
                if (dodge_back_st == GuardWalkStatus::OceanLost) {
                    if (out_hit_inland_boundary != nullptr) *out_hit_inland_boundary = true;
                    break;
                }
                if (!deep_ramp_pocket && dodge_back_st != GuardWalkStatus::Stalled && !ctx.should_stop()) {
                    const double inland_angle_dodge = (side == OceanSide::Left) ? 0.0 : VirtualJoystick::kPi;
                    double dodge_in_s = 0.0;
                    const auto dodge_in_st = walk_coastal_guarded(
                        ctx, stick, nav, inland_angle_dodge, 0.42, side, desired_offset_px,
                        /*stop_on_ocean=*/false, /*stop_on_front_ocean=*/false,
                        /*stop_on_shore_lane=*/false, /*stop_if_ocean_lost=*/false,
                        /*min_ocean_ratio=*/0.0, /*step_s=*/0.10, /*stall_confirm_ticks=*/3,
                        /*out_elapsed_s=*/&dodge_in_s, /*stop_on_pier=*/false, seg_ai,
                        /*allow_pier_exit=*/false, /*move_mag=*/0.82,
                        /*stop_on_inland_terrain=*/true, /*blind_bridge_terrain_guard=*/false);
                    inland_moved_s += dodge_in_s * 0.85;
                    if (dodge_in_st == GuardWalkStatus::OceanLost) {
                        if (out_hit_inland_boundary != nullptr) *out_hit_inland_boundary = true;
                        break;
                    }
                    if (dodge_in_s >= 0.25) {
                        phase1_deadline = std::min(deadline, std::max(phase1_deadline, ctx.clock->now_s() + 3.5));
                    }
                } else if (deep_ramp_pocket && dodge_back_s >= 0.35) {
                    phase1_deadline = std::min(deadline, std::max(phase1_deadline, ctx.clock->now_s() + 3.5));
                }
            }
            phase1_stall_reseated = true;
            stall_cnt = 0;
            phase1_no_motion_s = 0.0;
            phase1_anchor_t = -1.0;
            prev_f = {};
            prev_t = ctx.clock->now_s();
            continue;
        }

        const PierPhase1MoveDecision p1 = evaluate_pier_phase1_step(
            side, p_st, shifting_inland, seen_pier_beside, forward_s, stall_cnt);
        // R69b：必须连小码头的木斜坡引桥（side_front_px / total_px）也彻底甩过才允许结束 Phase 1，
        // 严禁刚避开甲板前缘就提前向海侧回切，一脚踩上斜坡走回木桥！
        const bool truly_clear_of_pier =
            p1.cleared_pier &&
            (p_st.near_feet_px < 1200) &&
            (p_st.under_feet_px < 800) &&
            (p_st.ahead_px < 3000) &&
            (p_st.side_front_px < tuning.phase1_clear_side_max_px) &&
            (p_st.total_px < tuning.phase1_clear_total_max_px);
        // R80：宽大码头必须连续 3 帧清桥且前推 >=1.1s + 陆移 >=0.6s 才算真正越过斜坡，彻底杜绝单帧闪丢 1.3s 假绕过！
        const bool moved_past_pier =
            saw_wide_pier
                ? (forward_s >= 1.10 && inland_moved_s >= 0.60)
                : ((forward_s >= 0.55) || (inland_moved_s >= 0.50 && phase1_step_count >= 3));
        if (truly_clear_of_pier && moved_past_pier) {
            ++clear_pier_streak;
            const int need_clear_streak = saw_wide_pier ? 3 : 2;
            if (clear_pier_streak >= need_clear_streak) {
                cleared_pier = true;
                handoff_seed_frame = std::move(cap.value);
                break;
            }
        } else {
            clear_pier_streak = 0;
        }

        // 先校验深入内陆丢海中止，避免 ocean_ratio < 0.03 时木码头分割置空误判为已越过码头。
        if ((prev_shifting_inland && inland_moved_s >= max_blind_inland_s && oc.ocean_ratio < 0.03) ||
            stall_cnt >= 9 || (phase1_stall_reseated && (stall_cnt >= 5 || phase1_no_motion_s >= 1.6)) ||
            phase1_no_motion_s >= 3.2) {
            return abort_backoff(/*hit_inland_boundary=*/false);
        }

        const bool early_clear_continue_inland =
            !hug_grass_edge &&
            p1.cleared_pier && (p_st.total_px >= 2500 || p_st.near_feet_px >= 1200 || inland_moved_s < 0.35);
        shifting_inland = hug_grass_edge ? false : (p1.cleared_pier ? early_clear_continue_inland : p1.shifting_inland);
        const bool pure_inland_step =
            !hug_grass_edge &&
            !p1.cleared_pier && p1.pure_inland_step &&
            !(stall_cnt >= 2 && p_st.under_feet_px < 1500 && p_st.near_feet_px < 3000 && p1.clearance_px > -120.0);
        // R74：当纯横向推内陆遇到斜坡侧壁顶滞（clearance <= -120 且 stall>=2 / no_motion>=0.75s）时，
        // 顺着斜坡倾角改推 back_inland_angle 4~5 拍滑出 V 形夹角，直到斜坡尖端退出前方。
        if (!hug_grass_edge && pure_inland_step && p1.clearance_px <= -120.0 &&
            (stall_cnt >= 2 || phase1_no_motion_s >= 0.75) &&
            sc.inland_grass_ratio < 0.45 && sc.inland_snow_ratio < 0.20) {
            pure_inland_stall_escape_steps = std::max(pure_inland_stall_escape_steps, 5);
        } else if (hug_grass_edge || p1.clearance_px > -60.0 || sc.inland_grass_ratio >= 0.45 || sc.inland_snow_ratio >= 0.20) {
            pure_inland_stall_escape_steps = 0;
        }
        const bool use_back_inland_escape = !hug_grass_edge && (pure_inland_stall_escape_steps > 0);
        if (use_back_inland_escape) {
            --pure_inland_stall_escape_steps;
        }
        const double inland_angle = (side == OceanSide::Left) ? 0.0 : VirtualJoystick::kPi;
        const bool moving_forward = !pure_inland_step && !use_back_inland_escape;
        const double edge_fwd_angle =
            (hug_grass_edge && p_st.ahead_px < 3500)
                ? (fwd_angle + ((side == OceanSide::Left) ? -0.16 : 0.16))
                : fwd_angle;
        const double move_angle = use_back_inland_escape
                                      ? back_inland_angle
                                      : (pure_inland_step
                                             ? inland_angle
                                             : (shifting_inland ? fwd_inland_angle : edge_fwd_angle));

        if (shifting_inland && inland_moved_s >= max_blind_inland_s && oc.ocean_ratio < 0.03) {
            return abort_backoff(/*hit_inland_boundary=*/false);
        }

        // R58/R60：绕码头步幅受 PierBypassTuningConfig 热更新控制（默认 1.0）。
        const double step_mag = std::clamp(tuning.step_mag, 0.45, 1.0);

        // 参照实录过桥视频：绕木栈道/码头时仅推摇杆斜前绕过桥尖，镜头偏航保持平行于海岸线（禁止向内陆大幅扭镜导致过桥后丢海）。
        last_move_angle = move_angle;
        last_step_mag = step_mag;
        advance_bypass_step(move_angle, 0.0, step_mag);
        ++phase1_step_count;
        prev_shifting_inland = shifting_inland;
        prev_moving_forward = moving_forward;
        prev_t = now_t;
        prev_f = std::move(cap.value);
    }

    if (!cleared_pier || ctx.should_stop()) {
        if (!ctx.should_stop()) {
            detail::emit_info(ctx, "木码头 Phase 1 绕行超时未清桥（fwd=" +
                                       std::to_string(static_cast<int>(forward_s * 10) / 10.0).substr(0, 4) +
                                       "s, inl=" +
                                       std::to_string(static_cast<int>(inland_moved_s * 10) / 10.0).substr(0, 4) +
                                       "s, wide=" + std::to_string(saw_wide_pier ? 1 : 0) +
                                       ", steps=" + std::to_string(phase1_step_count) + "）");
        }
        return false;
    }

    const double phase2_start = ctx.clock->now_s();
    const double phase2_deadline = std::min(
        deadline, phase2_start + (saw_wide_pier ? tuning.phase2_wide_deadline_s : tuning.phase2_deadline_s));
    const double seaward_angle = (side == OceanSide::Left) ? VirtualJoystick::kPi : 0.0;
    int ret_stall = 0;
    int phase2_seaward_steps = 0;
    int phase2_idle_joy_streak = 0;
    bool phase2_idle_joy_reseated = false;
    double last_ocean_ratio = 0.0;
    double last_seg_ocean_ratio = 0.0;
    double last_raw_deep_ocean_ratio = 0.0;
    PierObstacleState last_p_st{};
    bool last_pier_sf = true;
    ShoreFeatures phase2_anchor_feat{};
    double phase2_anchor_t = -1.0;
    std::optional<double> anchor_pier_top_y;
    double anchor_eff_ocean_ratio = -1.0;
    prev_f = {};

    while (!ctx.should_stop() && ctx.clock->now_s() < phase2_deadline) {
        Image cur_frame;
        if (!handoff_seed_frame.empty()) {
            cur_frame = std::move(handoff_seed_frame);
        } else {
            auto cap = ctx.frames->capture();
            if (!cap.ok() || cap.value.empty()) {
                return false;
            }
            cur_frame = std::move(cap.value);
        }
        const ImageView fv = cur_frame.view();
        const double now_t = ctx.clock->now_s();
        CoastalSceneSegment sc = segment_coastal_scene(fv, seg_ai, ctx.mapper, true, resolve_patrol_beach_seg(ctx, seg_ai, true), false);
        // R80：已确认进入真实木码头绕行后，不再用严格纹理梯度过滤挖空平滑木斜坡，避免单帧闪丢导致假报清桥。
        const OceanSegmentResult& oc = sc.ocean;
        const Image& pm = sc.pier_mask_small;
        const PierObstacleState p_st = analyze_pier_obstacle(pm.view());
        const bool pier_sf = is_pier_in_side_front(p_st);
        last_p_st = p_st;
        last_pier_sf = pier_sf;

        Image surf_mask;
        ImageView ret_mask_v = oc.mask_small.view();
        if (pier_phase2_allow_surf_extension(p_st, pier_sf)) {
            surf_mask = extend_ocean_with_surf(fv, oc.mask_small.view(), pm.view());
            if (!surf_mask.empty()) {
                ret_mask_v = surf_mask.view();
            }
        }
        // 绕码头归岸交回主巡海时按残余桥像素分层收紧安全余量：已清桥（<2k）仅留 +32px 立即贴回海面，
        // 仍有残余桥尾时保留 +55px 过桥余量，交回后由等高线平滑收紧，绝不把角色甩进干沙滩盲区。
        const double handoff_margin_px = (p_st.total_px < 2000) ? 32.0 : 55.0;
        const double handoff_offset_px = std::max(desired_offset_px, desired_offset_px + handoff_margin_px);
        const CoastlineAnalysis ca = analyze_coastline(ret_mask_v, side, handoff_offset_px);
        const double eff_ocean_ratio = std::max({ca.ocean_ratio, oc.ocean_ratio, sc.raw_deep_ocean_ratio});
        last_ocean_ratio = ca.ocean_ratio;
        last_seg_ocean_ratio = oc.ocean_ratio;
        last_raw_deep_ocean_ratio = sc.raw_deep_ocean_ratio;

        if (pier_phase2_should_handoff(ca, side, p_st, pier_sf,
                                       sc.raw_deep_ocean_ratio, oc.ocean_ratio, sc.beach_sand_ratio,
                                       /*allow_open_beach_handoff=*/phase2_seaward_steps >= 2)) {
            detail::emit_info(ctx, "木码头绕行完成并重新锁定海岸线，交回巡海");
            return true;
        }

        if (phase2_anchor_t < 0.0) {
            phase2_anchor_feat = extract_shore_features(fv, ret_mask_v);
            phase2_anchor_t = now_t;
            anchor_pier_top_y = p_st.pier_top_y_720;
            anchor_eff_ocean_ratio = eff_ocean_ratio;
        }

        double move_angle = fwd_angle;
        double cam_nudge = 0.0;
        const bool phase2_pier_still_close =
            pier_sf || (p_st.near_feet_px >= 1200) || (p_st.under_feet_px >= 600) ||
            (p_st.ahead_px >= 3000) || (p_st.side_front_px >= tuning.phase1_clear_side_max_px);
        if (phase2_pier_still_close) {
            // R69b：Phase 2 仍有木斜坡/引桥贴近时严禁向海侧切，改为斜前向陆避开斜坡！
            move_angle = fwd_inland_angle;
        } else {
            // R62/R64：仅在彻底失海且无残余桥尾时才纯向海快切；前 2 拍（宽大码头前 4 拍）一律沿 fwd_seaward_angle 斜前向海推进，
            // 同时拉离坡道口并平滑贴回水线，严防纯横切沿坡道口爬上大码头；清桥 4 拍后且全屏无桥（<1k）允许纯向海跨宽沙滩快归岸。
            const bool ocean_barely_visible = (eff_ocean_ratio < 0.035 && ca.ocean_ratio < 0.035);
            const int min_pure_seaward_steps = saw_wide_pier ? 4 : 2;
            const int max_pure_seaward_px = saw_wide_pier ? 1000 : 2000;
            const bool allow_pure_seaward = phase2_seaward_steps >= min_pure_seaward_steps &&
                                            ocean_barely_visible && p_st.total_px < max_pure_seaward_px;
            move_angle = allow_pure_seaward ? seaward_angle : fwd_seaward_angle;
            cam_nudge = (eff_ocean_ratio < 0.025) ? (-inland_cam_sign * 6.0) : 0.0;
        }
        if (ctx.mapper != nullptr && stick.is_multitouch() && stick.is_move_held() &&
            VirtualJoystick::is_hud_joystick_idle(fv, *ctx.mapper, stick.calibrated_center())) {
            if (++phase2_idle_joy_streak >= 2 && !phase2_idle_joy_reseated) {
                phase2_idle_joy_streak = 0;
                phase2_idle_joy_reseated = true;
                stick.release_camera(TouchReleaseReason::Interact);
                (void)stick.reseat(move_angle, 1.0, 0.06);
                ret_stall = 0;
                phase2_anchor_t = -1.0;
                prev_f = {};
                continue;
            }
        } else {
            phase2_idle_joy_streak = 0;
        }
        advance_bypass_step(move_angle, cam_nudge);
        if (!pier_sf) {
            ++phase2_seaward_steps;
        }

        // 平滑淡紫灰沙滩上帧间灰度 MAD 天然偏低：联合 4-DOF 静态地标位移、桥体后退下移及海面扩张判定真实进展；
        // 对开阔平滩采用 8 拍滞回，若停滞确认时前方已无桥且清晰见海，直接交回主巡海而非判失败倒车退回坡道。
        if (!prev_f.empty() && (now_t - phase2_start) >= 0.30) {
            const double mot = symmetric_bypass_scene_motion(prev_f.view(), fv, side, ret_mask_v);
            bool made_progress = (mot >= 1.25);
            bool refresh_anchor = false;
            if (!made_progress && anchor_pier_top_y.has_value() && p_st.pier_top_y_720.has_value() &&
                (*p_st.pier_top_y_720 - *anchor_pier_top_y) >= 14.0) {
                made_progress = true;
                refresh_anchor = true;
            }
            if (!made_progress && anchor_eff_ocean_ratio >= 0.0 &&
                (eff_ocean_ratio - anchor_eff_ocean_ratio) >= 0.015) {
                made_progress = true;
                refresh_anchor = true;
            }
            if ((now_t - phase2_anchor_t) >= 0.65) {
                ShoreFeatures cur_feat = extract_shore_features(fv, ret_mask_v);
                const ShoreMatchResult sm = match_shore_progress(phase2_anchor_feat, cur_feat);
                if (sm.matched && std::hypot(sm.dx_1280, sm.dy_1280) >= 24.0) {
                    made_progress = true;
                    phase2_anchor_feat = std::move(cur_feat);
                    phase2_anchor_t = now_t;
                    anchor_pier_top_y = p_st.pier_top_y_720;
                    anchor_eff_ocean_ratio = eff_ocean_ratio;
                    refresh_anchor = false;
                } else if (refresh_anchor || (now_t - phase2_anchor_t) >= 1.5) {
                    phase2_anchor_feat = std::move(cur_feat);
                    phase2_anchor_t = now_t;
                    anchor_pier_top_y = p_st.pier_top_y_720;
                    anchor_eff_ocean_ratio = eff_ocean_ratio;
                    refresh_anchor = false;
                }
            } else if (refresh_anchor) {
                anchor_pier_top_y = p_st.pier_top_y_720;
                anchor_eff_ocean_ratio = eff_ocean_ratio;
            }

            const bool on_open_smooth_sand =
                (!pier_sf && !p_st.in_no_go_zone && p_st.near_feet_px < 2000 && p_st.under_feet_px < 2500 &&
                 sc.beach_sand_ratio >= 0.35);
            const int stall_limit = (on_open_smooth_sand && p_st.total_px < 1000 && eff_ocean_ratio < 0.03)
                                        ? 16
                                        : (on_open_smooth_sand ? 8 : 5);
            if (!made_progress) {
                if (++ret_stall >= stall_limit) {
                    if (pier_phase2_should_handoff_on_exit(p_st, pier_sf, ca.ocean_ratio, oc.ocean_ratio,
                                                           sc.raw_deep_ocean_ratio)) {
                        detail::emit_info(ctx, "木码头已甩在身后且前方开阔见海，交回主巡海平滑贴岸");
                        return true;
                    }
                    break;
                }
            } else {
                ret_stall = 0;
            }
        }
        prev_f = std::move(cur_frame);
    }

    if (!ctx.should_stop() &&
        pier_phase2_should_handoff_on_exit(last_p_st, last_pier_sf, last_ocean_ratio, last_seg_ocean_ratio,
                                           last_raw_deep_ocean_ratio)) {
        detail::emit_info(ctx, "木码头已清除且视野见海，直接交回主巡海贴岸");
        return true;
    }
    // Phase 2 仅在 cleared_pier == true 后执行：已过桥时严禁执行 back_seaward_angle 倒车退回刚绕过的木码头坡道口！
    // 只有在真正深入内陆完全失海（<3%）且画面无残余码头（total_px < 1500）时，才允许沿纯向海方向谨慎归岸。
    const double final_eff_ocean = std::max({last_ocean_ratio, last_seg_ocean_ratio, last_raw_deep_ocean_ratio});
    if (!ctx.should_stop() && inland_moved_s >= 0.35 &&
        !last_pier_sf && !last_p_st.in_no_go_zone &&
        final_eff_ocean < 0.03 && last_p_st.total_px < 1500) {
        const double max_ret = (saw_wide_pier && last_p_st.total_px < 1000) ? 3.5 : 1.8;
        const double ret_dur = std::min(std::clamp(inland_moved_s * 0.90, 0.45, max_ret),
                                        std::max(0.0, deadline - ctx.clock->now_s()));
        if (ret_dur > 0.05) {
            const auto ret_st = walk_coastal_guarded(ctx, stick, nav, seaward_angle, ret_dur, side, desired_offset_px,
                                                     true, true, true, false, 0.075, 0.12, 3, nullptr,
                                                     /*stop_on_pier=*/true, seg_ai);
            if (ret_st == GuardWalkStatus::Ocean) {
                detail::emit_info(ctx, "木码头绕行后纯向海归岸成功，交回巡海");
                return true;
            }
        }
    }
    return false;
}

// 计算包含连通近岸白浪与青绿浅水带的真实水岸距（仅用于沙滩守护与向海收敛判定，绝不改变 2D 巡逻等高线偏移）：
// - 仅从面积达标的海面主连通域（与 plan_coastal_contour_2d 同门槛）出发做 8-连通扩张，屏蔽孤立噪点；
// - 严格保留冬季雪地防泛洪（远地冷白 >=16% 禁用白浪扩展）、木码头屏蔽、角色剪影屏蔽与 HUD 屏蔽；
// - 青绿浅水带限定冷青偏蓝水色（B-R>=6, G-R>=35, H∈[62..105], V>=115），对内陆草地/雪地/暖干沙滩扩张恒为 0px。
double compute_surf_aware_shore_dist_px(const ImageView& frame_bgr,
                                        const ImageView& ocean_mask,
                                        const ImageView& pier_mask,
                                        const CoordMapper* mapper,
                                        double fallback_dist_px) {
    if (ocean_mask.empty() || ocean_mask.channels() != 1 ||
        frame_bgr.empty() || frame_bgr.channels() < 3) {
        return fallback_dist_px;
    }
    const int w = ocean_mask.width();
    const int h = ocean_mask.height();
    const double scale_x = static_cast<double>(w) / 1280.0;
    const double scale_y = static_cast<double>(h) / 720.0;
    const double scale = 0.5 * (scale_x + scale_y);
    if (w < 16 || h < 16 || scale <= 1e-6) {
        return fallback_dist_px;
    }

    // 仅保留有效海洋主连通域作为扩张种子，防止内陆零星误检点拉低水岸距。
    const int min_oc_s = std::max(20, static_cast<int>(std::lround(4000.0 * scale * scale)));
    const int n_px = w * h;
    Image ocean_seed(w, h, 1, 0);
    std::vector<std::uint8_t> vis(static_cast<std::size_t>(n_px), 0);
    std::vector<int> comp_pts;
    std::vector<int> bfs_q;
    bfs_q.reserve(static_cast<std::size_t>(n_px / 4));
    constexpr int kDx[8] = {-1, 0, 1, -1, 1, -1, 0, 1};
    constexpr int kDy[8] = {-1, -1, -1, 0, 0, 1, 1, 1};
    int seed_nz = 0;

    for (int y = 0; y < h; ++y) {
        const std::uint8_t* orow = ocean_mask.row(y);
        for (int x = 0; x < w; ++x) {
            const int s = y * w + x;
            if (vis[static_cast<std::size_t>(s)] != 0 || orow[x] == 0) continue;
            comp_pts.clear();
            vis[static_cast<std::size_t>(s)] = 1;
            comp_pts.push_back(s);
            for (std::size_t qi = 0; qi < comp_pts.size(); ++qi) {
                const int idx = comp_pts[qi];
                const int cx = idx % w;
                const int cy = idx / w;
                for (int d = 0; d < 8; ++d) {
                    const int nx = cx + kDx[d];
                    const int ny = cy + kDy[d];
                    if (nx < 0 || nx >= w || ny < 0 || ny >= h) continue;
                    const int nidx = ny * w + nx;
                    if (vis[static_cast<std::size_t>(nidx)] == 0 && ocean_mask.row(ny)[nx] != 0) {
                        vis[static_cast<std::size_t>(nidx)] = 1;
                        comp_pts.push_back(nidx);
                    }
                }
            }
            if (static_cast<int>(comp_pts.size()) >= min_oc_s) {
                for (int idx : comp_pts) {
                    ocean_seed.row(idx / w)[idx % w] = 255;
                    bfs_q.push_back(idx);
                }
                seed_nz += static_cast<int>(comp_pts.size());
            }
        }
    }

    constexpr double kMinOceanRatio = 15000.0 / (1280.0 * 720.0);
    if (seed_nz <= 0 || static_cast<double>(seed_nz) < kMinOceanRatio * static_cast<double>(n_px)) {
        return fallback_dist_px;
    }

    const Image bgr24 = to_bgr24(frame_bgr);
    if (bgr24.empty()) {
        return fallback_dist_px;
    }
    const Image bgr_s = (bgr24.width() == w && bgr24.height() == h)
                            ? bgr24.clone()
                            : resize(bgr24.view(), w, h, InterpMode::Area);
    const Image hsv_s = bgr_to_hsv(bgr_s.view());
    const Image hud_valid = build_hud_valid_mask_small(w, h, /*bazaar_layout=*/false, mapper);
    const std::vector<float> dist_to_seed = compute_edt_l2(ocean_seed.view());
    if (dist_to_seed.size() != static_cast<std::size_t>(n_px)) {
        return fallback_dist_px;
    }

    // 0.18*w（320x180 约 57.6px，等效 720p ~230px）覆盖晴天宽白浪与青绿浅水带，且严格要求与海面 8-连通。
    const float max_near_dist = 0.18f * static_cast<float>(w);
    const int ground_y0 = std::clamp(static_cast<int>(std::lround(h * 0.30)), 0, std::max(0, h - 1));
    int far_ground_total = 0;
    int far_ground_white = 0;

    Image surf_white(w, h, 1, 0);
    Image shallow_aqua(w, h, 1, 0);
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* vr = hud_valid.row(y);
        const std::uint8_t* br = bgr_s.row(y);
        const std::uint8_t* hr = hsv_s.row(y);
        const float* dr = dist_to_seed.data() + static_cast<std::size_t>(y * w);
        std::uint8_t* wr = surf_white.row(y);
        std::uint8_t* ar = shallow_aqua.row(y);
        for (int x = 0; x < w; ++x) {
            if (vr[x] == 0) continue;
            const int b = br[x * 3 + 0];
            const int g = br[x * 3 + 1];
            const int r = br[x * 3 + 2];
            const int hh = hr[x * 3 + 0];
            const int s = hr[x * 3 + 1];
            const int v = hr[x * 3 + 2];
            const bool bright_white_surf =
                (v >= 175 && r >= 120 && (b - r) >= -10 && (g - r) >= -5 && (b - g) >= -18);
            // 叠加在浅青水上的浪花（G 略高于 B，仍保持冷中性 B>=R+2、低饱和 S<=95，排除暖沙滩与草地）。
            const bool aqua_foam_surf =
                (v >= 165 && r >= 125 && (b - r) >= 2 && (g - r) >= 12 && s <= 95);
            const bool night_cool_surf =
                (v >= 132 && b >= 120 && r >= 55 && (b - r) >= 18 && (b - g) >= -4 && (g - r) >= -6);
            const bool is_white_surf = bright_white_surf || aqua_foam_surf || night_cool_surf;
            // 与深海相连的日间青绿/浅青水带：B-R>=6 彻底排除 R>B 的内陆草地与暖沙滩，V>=115 排除暗岩阴影。
            const bool is_shallow_aqua =
                (hh >= 62 && hh <= 105 && s >= 70 && v >= 115 &&
                 (b - r) >= 6 && (g - r) >= 35 && r * 100 <= g * 65);
            if (dr[x] <= max_near_dist) {
                if (is_white_surf) wr[x] = 255;
                if (is_shallow_aqua) ar[x] = 255;
            } else if (y >= ground_y0) {
                ++far_ground_total;
                if (is_white_surf) ++far_ground_white;
            }
        }
    }

    const bool snowy_bg =
        (far_ground_total > 0 &&
         static_cast<double>(far_ground_white) >= 0.16 * static_cast<double>(far_ground_total));

    Image cand(w, h, 1, 0);
    int cand_cnt = 0;
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* wr = surf_white.row(y);
        const std::uint8_t* ar = shallow_aqua.row(y);
        std::uint8_t* cr = cand.row(y);
        for (int x = 0; x < w; ++x) {
            if ((!snowy_bg && wr[x] != 0) || ar[x] != 0) {
                cr[x] = 255;
                ++cand_cnt;
            }
        }
    }
    if (cand_cnt <= 0) {
        return fallback_dist_px;
    }

    const bool has_pier = !pier_mask.empty() && pier_mask.channels() == 1;
    Image pier_s;
    if (has_pier) {
        pier_s = (pier_mask.width() == w && pier_mask.height() == h)
                     ? Image::from_view(pier_mask)
                     : resize(pier_mask, w, h, InterpMode::Nearest);
    }
    const int avatar_cx = w / 2;
    const int avatar_cy = static_cast<int>(static_cast<double>(h) * 0.58);
    const int avatar_r = std::max(6, static_cast<int>(static_cast<double>(w) * 0.038));
    const int avatar_r2 = avatar_r * avatar_r;
    auto apply_exclusions = [&](Image& mask) {
        for (int y = 0; y < h; ++y) {
            const std::uint8_t* vr = hud_valid.row(y);
            const std::uint8_t* pr = has_pier ? pier_s.row(y) : nullptr;
            std::uint8_t* mr = mask.row(y);
            for (int x = 0; x < w; ++x) {
                if (vr[x] == 0 || (pr != nullptr && pr[x] != 0)) {
                    mr[x] = 0;
                }
            }
        }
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

    apply_exclusions(cand);
    const Image close_ker = make_ellipse_kernel(3, 3);
    cand = dilate_binary(cand.view(), close_ker.view());
    cand = erode_binary(cand.view(), close_ker.view());
    apply_exclusions(cand);

    // 从 ocean_seed 出发 8-连通扩张，确保仅并入与真实海面物理连通的近岸浪花与浅水带。
    Image ext = std::move(ocean_seed);
    for (std::size_t qi = 0; qi < bfs_q.size(); ++qi) {
        const int idx = bfs_q[qi];
        const int cx = idx % w;
        const int cy = idx / w;
        for (int d = 0; d < 8; ++d) {
            const int nx = cx + kDx[d];
            const int ny = cy + kDy[d];
            if (nx < 0 || nx >= w || ny < 0 || ny >= h) continue;
            if (ext.row(ny)[nx] == 0 && cand.row(ny)[nx] != 0) {
                ext.row(ny)[nx] = 255;
                bfs_q.push_back(ny * w + nx);
            }
        }
    }

    const std::vector<float> ext_dist = compute_edt_l2(ext.view());
    if (ext_dist.size() != static_cast<std::size_t>(n_px)) {
        return fallback_dist_px;
    }
    const int p_ix = std::clamp(static_cast<int>(std::lround(640.0 * scale_x)), 0, w - 1);
    const int p_iy = std::clamp(static_cast<int>(std::lround(420.0 * scale_y)), 0, h - 1);
    const double surf_dist_px =
        static_cast<double>(ext_dist[static_cast<std::size_t>(p_iy * w + p_ix)]) / scale;
    return std::min(fallback_dist_px, surf_dist_px);
}

// 计算 320x180 水域掩膜在 720p 指定近前走廊矩形内的水域像素占比（供巨石端壁检测在黄昏/暗光下复用 ONNX 水侧封堵）。
double compute_corridor_water_ratio(const ImageView& mask_small,
                                    int x0_720,
                                    int x1_720,
                                    int y0_720,
                                    int y1_720) {
    if (mask_small.empty() || mask_small.channels() != 1) return 0.0;
    const int mw = mask_small.width();
    const int mh = mask_small.height();
    const int sx0 = std::clamp(x0_720 * mw / 1280, 0, mw);
    const int sx1 = std::clamp(x1_720 * mw / 1280, sx0, mw);
    const int sy0 = std::clamp(y0_720 * mh / 720, 0, mh);
    const int sy1 = std::clamp(y1_720 * mh / 720, sy0, mh);
    int total = 0;
    int hits = 0;
    for (int y = sy0; y < sy1; ++y) {
        const std::uint8_t* row = mask_small.row(y);
        for (int x = sx0; x < sx1; ++x) {
            ++total;
            if (row[x] != 0) ++hits;
        }
    }
    return (total > 0) ? (static_cast<double>(hits) / static_cast<double>(total)) : 0.0;
}

// 绕障成功后斜向/纯向海贴回海岸线（零转镜避免回撞弯壁，深内陆短时丢海时切纯向海走回；支持码头防踩保护）。
bool return_seaward_after_bypass(TaskContext& ctx,
                                 VirtualJoystick& stick,
                                 nav::NavSession& nav,
                                 OceanSide side,
                                 double desired_offset_px,
                                 double max_duration_s,
                                 const CoastalSegmenterAI* seg_ai = nullptr,
                                 double target_max_ocean_dist_px = 0.0,
                                 bool stop_on_pier = false) {
    if (side == OceanSide::None || max_duration_s <= 0.0) return false;
    const double seaward_angle = (side == OceanSide::Left) ? VirtualJoystick::kPi : 0.0;
    const double diag_angle = (side == OceanSide::Left) ? (-VirtualJoystick::kPi * 0.75) : (-VirtualJoystick::kPi * 0.25);
    const double t0 = ctx.clock->now_s();
    int stall_cnt = 0;
    int step_idx = 0;
    int tidal_confirm_streak = 0;
    bool stalled_out = false;
    bool hit_pier = false;
    bool hit_inland_abort = false;
    bool reached_lane = false;
    bool saw_tidal_flat = false;
    double initial_grass_ratio = -1.0;
    double last_dist_px = 1e9;
    double last_ocean_r = 0.0;
    double last_deep_ocean_r = 0.0;
    Image prev_f;

    while ((ctx.clock->now_s() - t0) < max_duration_s && !ctx.should_stop()) {
        auto cap = ctx.frames->capture();
        if (!cap.ok()) break;
        const ImageView fv = cap.value.view();
        const CoastalSceneSegment sc = segment_coastal_scene(fv, seg_ai, ctx.mapper, true, resolve_patrol_beach_seg(ctx, seg_ai, true), false);
        if (stop_on_pier) {
            const PierObstacleState pst = analyze_pier_obstacle(sc.pier_mask_small.view());
            if (is_pier_guarded_walk_blocked(pst) || is_pier_in_side_front(pst) || pst.ahead_px >= 4000) {
                hit_pier = true;
                break;
            }
        }
        const Image surf_oc = (sc.ocean.ocean_ratio >= 0.03)
                                  ? extend_ocean_with_surf(fv, sc.ocean.mask_small.view(), sc.pier_mask_small.view())
                                  : Image{};
        const ImageView mask_v = surf_oc.empty() ? sc.ocean.mask_small.view() : surf_oc.view();
        const auto ca = analyze_coastline(mask_v, side, desired_offset_px);
        last_ocean_r = ca.ocean_ratio;
        last_deep_ocean_r = sc.raw_deep_ocean_ratio;
        if (sc.on_tidal_flat) {
            saw_tidal_flat = true;
        }
        const double front_star_grass = detail::detect_front_star_grass_ratio(
            fv, mask_v, sc.pier_mask_small.view(), sc.tidal_mask_small.view());
        const double eff_grass = std::max(sc.inland_grass_ratio, front_star_grass);
        if (initial_grass_ratio < 0.0) {
            initial_grass_ratio = eff_grass;
        }
        const bool terrain_abort_hint =
            detail::should_abort_inland_bypass_for_terrain(fv, sc, ca.ocean_ratio, /*blind_bridge_mode=*/false);

        if (target_max_ocean_dist_px > 0.0) {
            const auto cp = plan_coastal_contour_2d(mask_v, side, sc.pier_mask_small.view(), desired_offset_px);
            double raw_d = 1e9;
            double surf_d = 1e9;
            if (cp.has_value()) {
                raw_d = cp->player_ocean_dist_px;
                surf_d = (raw_d > target_max_ocean_dist_px)
                             ? compute_surf_aware_shore_dist_px(
                                   fv, mask_v, sc.pier_mask_small.view(), ctx.mapper, raw_d)
                             : raw_d;
            }
            const SeawardReturnStepDecision step_dec = evaluate_seaward_return_step(
                sc.on_tidal_flat, ca.ocean_ratio, sc.raw_deep_ocean_ratio,
                ca.front_ocean_ratio, ca.ahead_corridor_water_ratio,
                sc.beach_sand_ratio, eff_grass, sc.inland_snow_ratio, initial_grass_ratio,
                step_idx, cp.has_value(), raw_d, surf_d, target_max_ocean_dist_px,
                false, false, terrain_abort_hint);
            if (cp.has_value()) {
                last_dist_px = step_dec.effective_dist_px;
            }
            if (step_dec.abort_inland) {
                hit_inland_abort = true;
                break;
            }
            if (step_dec.reached_lane) {
                if (!sc.on_tidal_flat || (++tidal_confirm_streak >= 2) ||
                    (sc.raw_deep_ocean_ratio >= 0.14 && ca.ocean_ratio >= 0.16)) {
                    reached_lane = true;
                    break;
                }
            } else {
                tidal_confirm_streak = 0;
            }
            if (!prev_f.empty() && (ctx.clock->now_s() - t0) >= 0.10) {
                if (symmetric_bypass_scene_motion(prev_f.view(), fv, side, sc.ocean.mask_small.view()) < 1.25) {
                    if (++stall_cnt >= 3) {
                        stalled_out = true;
                        break;
                    }
                } else {
                    stall_cnt = 0;
                }
            }
            const bool need_pure_seaward =
                (ca.ocean_ratio < 0.06) ||
                (!cp.has_value()) ||
                (last_dist_px > target_max_ocean_dist_px + 22.0);
            const double move_ang = need_pure_seaward ? seaward_angle : diag_angle;
            (void)stick.step_move(move_ang, 1.0, 0.12, /*release_after=*/false);
            nav::record_kinematic_step(nav, move_ang, 1.0, 0.12);
            prev_f = std::move(cap.value);
            ++step_idx;
            continue;
        }
        const bool on_lane = ca.steer_err_x_720.has_value() &&
                             ((side == OceanSide::Left && *ca.steer_err_x_720 >= -85.0) ||
                              (side == OceanSide::Right && *ca.steer_err_x_720 <= 85.0));
        const SeawardReturnStepDecision step_dec = evaluate_seaward_return_step(
            sc.on_tidal_flat, ca.ocean_ratio, sc.raw_deep_ocean_ratio,
            ca.front_ocean_ratio, ca.ahead_corridor_water_ratio,
            sc.beach_sand_ratio, eff_grass, sc.inland_snow_ratio, initial_grass_ratio,
            step_idx, false, 1e9, 1e9, 0.0,
            ca.steer_err_x_720.has_value(), on_lane, terrain_abort_hint);
        if (step_dec.abort_inland) {
            hit_inland_abort = true;
            break;
        }
        if (step_dec.reached_lane) {
            if (!sc.on_tidal_flat || (++tidal_confirm_streak >= 2) ||
                (sc.raw_deep_ocean_ratio >= 0.14 && ca.ocean_ratio >= 0.16)) {
                reached_lane = true;
                break;
            }
        } else {
            tidal_confirm_streak = 0;
        }
        const double move_ang = (ca.ocean_ratio < 0.05) ? seaward_angle : diag_angle;
        (void)stick.step_move(move_ang, 1.0, 0.12, /*release_after=*/false);
        nav::record_kinematic_step(nav, move_ang, 1.0, 0.12);
        if (!prev_f.empty() && (ctx.clock->now_s() - t0) >= 0.25) {
            if (symmetric_bypass_scene_motion(prev_f.view(), fv, side, sc.ocean.mask_small.view()) < 1.25) {
                if (++stall_cnt >= 3) {
                    stalled_out = true;
                    break;
                }
            } else {
                stall_cnt = 0;
            }
        }
        prev_f = std::move(cap.value);
        ++step_idx;
    }
    stick.release_move();
    if (hit_pier || hit_inland_abort) return false;
    if (reached_lane) return true;
    if (saw_tidal_flat) {
        // 宽浅滩场景严禁仅凭 oc>=3% 假判归岸成功，必须确认实测真实深海且未失步。
        return !stalled_out && (last_deep_ocean_r >= 0.10) && (last_ocean_r >= 0.12) &&
               (target_max_ocean_dist_px <= 0.0 || last_dist_px <= target_max_ocean_dist_px + 30.0);
    }
    if (target_max_ocean_dist_px > 0.0) {
        // 指定贴岸距离目标时必须校验真实水岸距确已收敛，严禁仅凭远海占比 >=4.5% 误报成功导致顶墙循环。
        return !stalled_out && (last_dist_px <= target_max_ocean_dist_px + 30.0);
    }
    return !stalled_out && (last_ocean_r >= 0.045);
}

// 阶梯内陆绕障 + 实时草地/雪地早停守卫 + 任意中止对称回退海侧恢复：
// - 全程记录 inland_walked_s 与 applied_yaw_dx，并在无海盲推（绕桥）或持续疾跑模式下断疾跑降幅至 0.72 控速推进；
// - 每拍检查实时草地/雪地边界早停，严禁穿透沙滩冲进内陆果树草地纵深；
// - 任意中止先回正偏航，再按 1.45x（常规 1.20x）对称补偿退回海侧并支持码头防踩（遇码头自动改斜退绕回沙滩）。
int try_inland_bypass_with_recovery(TaskContext& ctx,
                                    VirtualJoystick& stick,
                                    nav::NavSession& nav,
                                    OceanSide side,
                                    double desired_offset_px,
                                    int max_stages = 3,
                                    double min_ocean_ratio = 0.12,
                                    const CoastalSegmenterAI* seg_ai = nullptr,
                                    bool continuous_sprint_active = false,
                                    bool avoid_pier = false) {
    const bool blind_bridge_mode = (min_ocean_ratio <= 0.01);
    const int stage_limit = std::clamp(max_stages, 0, blind_bridge_mode ? 2 : 3);
    if (side == OceanSide::None || stage_limit <= 0) return 0;
    struct StickReleaseGuard {
        VirtualJoystick& stick_ref;
        ~StickReleaseGuard() noexcept { stick_ref.release_move(); }
    } exit_guard{stick};
    stick.release_move();

    const double inland_angle = (side == OceanSide::Left) ? 0.0 : VirtualJoystick::kPi;
    const double seaward_angle = (side == OceanSide::Left) ? VirtualJoystick::kPi : 0.0;
    const double back_inland_angle = (side == OceanSide::Left) ? (VirtualJoystick::kPi * 0.25) : (VirtualJoystick::kPi * 0.75);
    const double back_seaward_angle = (side == OceanSide::Left) ? (VirtualJoystick::kPi * 0.75) : (VirtualJoystick::kPi * 0.25);
    const double fwd_angle = -VirtualJoystick::kPi * 0.5;
    const double inland_yaw = (side == OceanSide::Left) ? 55.0 : -55.0;

    // 入口预检：若进入前已触及内陆草地/雪地边界，严禁继续向内陆盲推，直接带码头保护向海回拉返回。
    if (auto pre_cap = ctx.frames->capture(); pre_cap.ok() && !pre_cap.value.empty()) {
        const ImageView pfv = pre_cap.value.view();
        const CoastalSceneSegment psc = segment_coastal_scene(pfv, seg_ai, ctx.mapper, true, resolve_patrol_beach_seg(ctx, seg_ai, true), false);
        if (detail::should_abort_inland_bypass_for_terrain(pfv, psc, psc.ocean.ocean_ratio, blind_bridge_mode)) {
            detail::emit_warn(ctx, "当前已逼近内陆草地/雪地边界，中止深内陆绕行并向海侧回拉……");
            (void)return_seaward_after_bypass(ctx, stick, nav, side, desired_offset_px, 1.4, seg_ai, 0.0, avoid_pier);
            return 0;
        }
    }

    if ((blind_bridge_mode || continuous_sprint_active) && !ctx.should_stop()) {
        // 断开持续疾跑惯性，后续内陆横推统一降幅至 0.72 步行控速，防止高移速一脚冲穿宽沙滩。
        stick.set_sprinting_state(false);
        ctx.clock->sleep_s(0.08);
        if (ctx.should_stop()) return 0;
    }

    const double inland_mag = (blind_bridge_mode || continuous_sprint_active) ? 0.72 : 1.0;
    const double inland_step_s = (blind_bridge_mode || continuous_sprint_active) ? 0.08 : 0.10;
    const double sprint_dur_scale = continuous_sprint_active ? 0.80 : 1.0;
    // 无海盲推（木码头深内陆绕桥）累计内陆横推封顶 1.85s（仍受实时草地/雪地早停保护），兼顾宽码头+灯塔绕行纵深。
    const double max_total_inland_s = blind_bridge_mode ? 1.85 : 2.20;

    double applied_yaw_dx = 0.0;
    double inland_walked_s = 0.0;

    auto unwind_yaw = [&]() {
        if (std::abs(applied_yaw_dx) > 1e-3 && !ctx.should_stop()) {
            (void)stick.drag_camera(-applied_yaw_dx, 0.0, 3, 0.015, false);
            nav::record_cam_drag_yaw(nav, -applied_yaw_dx);
            applied_yaw_dx = 0.0;
        }
    };

    auto step_off_pier_if_needed = [&](const PierObstacleState& pst) {
        if (ctx.should_stop()) return;
        const bool on_or_hugging_pier =
            is_pier_guarded_walk_blocked(pst) || is_pier_in_side_front(pst) || pst.ahead_px >= 4000;
        if (!on_or_hugging_pier) return;
        const int eff_feet_px = std::max(pst.near_feet_px, pst.under_feet_px);
        detail::emit_warn(ctx, "深内陆绕桥末检仍存在木码头/甲板威胁（前方 " +
                                   std::to_string(pst.ahead_px / 1000) + "k，脚下 " +
                                   std::to_string(eff_feet_px / 1000) +
                                   "k），禁止误报成功并沿后内陆撤离甲板……");
        const bool need_jump = (eff_feet_px >= 2000 || pst.in_no_go_zone);
        const double escape_dur = need_jump ? 0.55 : 0.38;
        (void)walk_coastal_guarded(ctx, stick, nav, back_inland_angle, escape_dur, side, desired_offset_px,
                                   /*stop_on_ocean=*/false, /*stop_on_front_ocean=*/false,
                                   /*stop_on_shore_lane=*/false, /*stop_if_ocean_lost=*/false,
                                   0.0, 0.10, 3, nullptr, /*stop_on_pier=*/false, seg_ai, false,
                                   inland_mag, /*stop_on_inland_terrain=*/true,
                                   /*blind_bridge_terrain_guard=*/true);
        if (need_jump && !ctx.should_stop()) {
            (void)stick.tap_slot("jump_button", 0.04);
        }
    };

    auto abort_and_recover = [&](bool hit_inland_terrain = false) -> int {
        if (ctx.should_stop()) return 0;
        if (hit_inland_terrain) {
            detail::emit_warn(ctx, "深内陆绕障触及内陆草地/雪地边界立即早停，对称回退海侧……");
        }
        unwind_yaw();
        if (avoid_pier && !hit_inland_terrain && !ctx.should_stop()) {
            // 若中止瞬间已经贴近或踏上木码头/甲板，严禁再向海侧回推把角色送进甲板深处，改沿后内陆下坡撤离。
            if (auto ab_cap = ctx.frames->capture(); ab_cap.ok() && !ab_cap.value.empty()) {
                const CoastalSceneSegment ab_sc = segment_coastal_scene(ab_cap.value.view(), seg_ai, ctx.mapper, true, resolve_patrol_beach_seg(ctx, seg_ai, true), false);
                const PierObstacleState ab_pst = analyze_pier_obstacle(ab_sc.pier_mask_small.view());
                if (is_pier_guarded_walk_blocked(ab_pst) || is_pier_in_side_front(ab_pst)) {
                    step_off_pier_if_needed(ab_pst);
                    return 0;
                }
            }
        }
        if (inland_walked_s > 0.0 && !ctx.should_stop()) {
            const double ret_scale = (continuous_sprint_active || blind_bridge_mode) ? 1.45 : 1.20;
            const double ret_dur = std::clamp(inland_walked_s * ret_scale + 0.25, 0.45, 2.8);
            const auto ret_st = walk_coastal_guarded(ctx, stick, nav, seaward_angle, ret_dur, side, desired_offset_px,
                                                     /*stop_on_ocean=*/false, /*stop_on_front_ocean=*/true,
                                                     /*stop_on_shore_lane=*/true, /*stop_if_ocean_lost=*/false,
                                                     0.075, 0.12, 3, nullptr, /*stop_on_pier=*/avoid_pier, seg_ai);
            if (ret_st == GuardWalkStatus::Pier && !ctx.should_stop()) {
                // 正向回海遇木码头禁区时改沿「后+海」斜退，绕回码头后方沙滩水线且 0 踩码头。
                const double back_ret_dur = std::clamp(inland_walked_s * 1.15 + 0.35, 0.55, 2.2);
                (void)walk_coastal_guarded(ctx, stick, nav, back_seaward_angle, back_ret_dur, side, desired_offset_px,
                                           false, true, true, false, 0.075, 0.12, 3, nullptr,
                                           /*stop_on_pier=*/true, seg_ai);
            }
            if (!ctx.should_stop()) {
                if (auto post_cap = ctx.frames->capture(); post_cap.ok() && !post_cap.value.empty()) {
                    const CoastalSceneSegment post_sc = segment_coastal_scene(post_cap.value.view(), seg_ai, ctx.mapper, true, resolve_patrol_beach_seg(ctx, seg_ai, true), false);
                    if (post_sc.ocean.ocean_ratio < 0.04) {
                        (void)return_seaward_after_bypass(ctx, stick, nav, side, desired_offset_px, 1.4, seg_ai, 0.0,
                                                          avoid_pier);
                    }
                }
            }
        }
        return 0;
    };

    // 初始斜退脱钩。
    const double init_dur = (blind_bridge_mode ? 0.22 : 0.30) * sprint_dur_scale;
    double dt_init = 0.0;
    bool hit_terrain_init = false;
    const auto r_init = walk_coastal_guarded(ctx, stick, nav, back_inland_angle, init_dur, side, desired_offset_px,
                                             false, false, false, true, min_ocean_ratio, inland_step_s, 3, &dt_init,
                                             false, seg_ai, false, inland_mag,
                                             /*stop_on_inland_terrain=*/true,
                                             /*blind_bridge_terrain_guard=*/blind_bridge_mode, &hit_terrain_init);
    if (r_init == GuardWalkStatus::Stopped) return 0;
    if (r_init == GuardWalkStatus::OceanLost) {
        inland_walked_s += std::clamp(dt_init, 0.12, init_dur);
        return abort_and_recover(hit_terrain_init);
    }
    if (r_init != GuardWalkStatus::Done && r_init != GuardWalkStatus::Stalled) return 0;
    if (r_init == GuardWalkStatus::Done) {
        inland_walked_s += init_dur;
    } else {
        inland_walked_s += std::clamp(dt_init, 0.0, init_dur);
    }

    const std::array<std::pair<double, double>, 3> stages =
        blind_bridge_mode
            ? std::array<std::pair<double, double>, 3>{{{0.42, 0.80}, {0.48, 1.15}, {0.0, 0.0}}}
            : std::array<std::pair<double, double>, 3>{{{0.35, 0.90}, {0.65, 1.40}, {0.75, 1.70}}};
    for (int idx = 0; idx < stage_limit; ++idx) {
        const auto [raw_inland_dur, fwd_dur] = stages[static_cast<std::size_t>(idx)];
        if (raw_inland_dur <= 1e-3 || fwd_dur <= 1e-3) {
            break;
        }
        if (idx > 0) {
            const double back_rem = std::min((blind_bridge_mode ? 0.18 : 0.25) * sprint_dur_scale,
                                             std::max(0.0, max_total_inland_s - inland_walked_s));
            if (back_rem <= 0.04) {
                return abort_and_recover();
            }
            double dt_b = 0.0;
            bool hit_terrain_b = false;
            const auto rb = walk_coastal_guarded(ctx, stick, nav, back_inland_angle, back_rem, side, desired_offset_px,
                                                 false, false, false, true, min_ocean_ratio, inland_step_s, 3, &dt_b,
                                                 false, seg_ai, false, inland_mag,
                                                 /*stop_on_inland_terrain=*/true,
                                                 /*blind_bridge_terrain_guard=*/blind_bridge_mode, &hit_terrain_b);
            if (rb == GuardWalkStatus::Done) inland_walked_s += back_rem;
            else if (rb == GuardWalkStatus::OceanLost) inland_walked_s += std::clamp(dt_b, 0.08, back_rem);
            else if (rb == GuardWalkStatus::Stalled) inland_walked_s += std::clamp(dt_b, 0.0, back_rem);
            if (rb == GuardWalkStatus::Stopped || rb == GuardWalkStatus::OceanLost) {
                return abort_and_recover(hit_terrain_b);
            }
        }

        const double inland_dur = std::min(raw_inland_dur * sprint_dur_scale,
                                           std::max(0.0, max_total_inland_s - inland_walked_s));
        if (inland_dur <= 0.04) {
            return abort_and_recover();
        }
        double dt_in = 0.0;
        bool hit_terrain_in = false;
        const auto rin = walk_coastal_guarded(ctx, stick, nav, inland_angle, inland_dur, side, desired_offset_px,
                                              false, false, false, true, min_ocean_ratio, inland_step_s, 3, &dt_in,
                                              false, seg_ai, false, inland_mag,
                                              /*stop_on_inland_terrain=*/true,
                                              /*blind_bridge_terrain_guard=*/blind_bridge_mode, &hit_terrain_in);
        if (rin == GuardWalkStatus::OceanLost) {
            inland_walked_s += std::clamp(dt_in, 0.35 * inland_dur, inland_dur);
            return abort_and_recover(hit_terrain_in);
        }
        if (rin == GuardWalkStatus::Stopped) return abort_and_recover();

        bool inland_blocked_deep = false;
        if (rin != GuardWalkStatus::Done) {
            inland_walked_s += std::clamp(dt_in, 0.0, inland_dur);
            // Stalled 也可能只是被石头顶住；先继续尝试前进腿，让 P1-2 的内陆偏移真正生效。
            inland_blocked_deep = true;
        } else {
            inland_walked_s += inland_dur;
        }

        if (avoid_pier && !ctx.should_stop()) {
            // 绕桥前走腿前硬复检木坡道包络：若坡道仍封锁中线或侧隙不足 50px，先有界补一段纯内陆横移；
            // 若仍未清出包络则直接安全中止撤离，严禁仅横移 ~0.2-0.3s 就直推 0.8s 爬上木坡道中段。
            auto pier_blocks_fwd_leg = [&](const PierObstacleState& pst_chk) -> bool {
                if (is_pier_guarded_walk_blocked(pst_chk)) return true;
                if (pst_chk.total_px < 3500) return false;
                const PierPhase1MoveDecision p1_chk =
                    evaluate_pier_phase1_step(side, pst_chk, /*prev_shifting_inland=*/true,
                                              /*seen_pier_beside=*/true, /*forward_s=*/0.0, /*stall_cnt=*/0);
                return !p1_chk.cleared_pier && (p1_chk.wide_wall_ahead || p1_chk.clearance_px < 50.0);
            };
            auto check_fwd_pier_blocked = [&]() -> int {
                auto fc = ctx.frames->capture();
                if (!fc.ok() || fc.value.empty()) return -1;
                const CoastalSceneSegment fsc = segment_coastal_scene(fc.value.view(), seg_ai, ctx.mapper, true, resolve_patrol_beach_seg(ctx, seg_ai, true), false);
                const PierObstacleState fpst = analyze_pier_obstacle(fsc.pier_mask_small.view());
                return pier_blocks_fwd_leg(fpst) ? 1 : 0;
            };
            int blk = check_fwd_pier_blocked();
            if (blk < 0) return abort_and_recover();
            if (blk > 0 && !inland_blocked_deep) {
                const double extra_inland = std::min(0.42 * sprint_dur_scale,
                                                     std::max(0.0, max_total_inland_s - inland_walked_s));
                if (extra_inland > 0.06) {
                    double dt_ex = 0.0;
                    bool hit_terrain_ex = false;
                    const auto rex = walk_coastal_guarded(ctx, stick, nav, inland_angle, extra_inland, side,
                                                          desired_offset_px, false, false, false, true,
                                                          min_ocean_ratio, inland_step_s, 3, &dt_ex, false, seg_ai,
                                                          false, inland_mag, /*stop_on_inland_terrain=*/true,
                                                          /*blind_bridge_terrain_guard=*/blind_bridge_mode,
                                                          &hit_terrain_ex);
                    if (rex == GuardWalkStatus::OceanLost) {
                        inland_walked_s += std::clamp(dt_ex, 0.35 * extra_inland, extra_inland);
                        return abort_and_recover(hit_terrain_ex);
                    }
                    if (rex == GuardWalkStatus::Stopped) return abort_and_recover();
                    inland_walked_s +=
                        (rex == GuardWalkStatus::Done) ? extra_inland : std::clamp(dt_ex, 0.0, extra_inland);
                    blk = check_fwd_pier_blocked();
                    if (blk < 0) return abort_and_recover();
                }
            }
            if (blk > 0) {
                return abort_and_recover();
            }
        }

        if (idx <= 1) {
            (void)stick.drag_camera(inland_yaw, 0.0, 3, 0.015, false);
            nav::record_cam_drag_yaw(nav, inland_yaw);
            applied_yaw_dx += inland_yaw;
            ctx.clock->sleep_s(0.06);
            if (ctx.should_stop()) return 0;
        }

        const double fwd_mag = (blind_bridge_mode || continuous_sprint_active) ? 0.80 : 1.0;
        bool hit_terrain_f = false;
        const auto rf = walk_coastal_guarded(ctx, stick, nav, fwd_angle, fwd_dur, side, desired_offset_px,
                                             false, true, false, true, min_ocean_ratio, 0.10, 3, nullptr,
                                             /*stop_on_pier=*/avoid_pier, seg_ai, false, fwd_mag,
                                             /*stop_on_inland_terrain=*/true,
                                             /*blind_bridge_terrain_guard=*/blind_bridge_mode, &hit_terrain_f);
        if (rf == GuardWalkStatus::Stopped || rf == GuardWalkStatus::OceanLost) {
            return abort_and_recover(hit_terrain_f);
        }
        if (!avoid_pier && rf == GuardWalkStatus::Ocean && !ctx.should_stop()) {
            // R20-C：非码头浅滩凹湾轻绕前走腿遇前方海面安全停步时，复抓 1 帧确认处于浅滩且无巨石死角，
            // 保留当前内陆偏转角（跳过 unwind_yaw 与 return_seaward_after_bypass）直接交回巡海。
            if (auto oc_cap = ctx.frames->capture(); oc_cap.ok() && !oc_cap.value.empty()) {
                const ImageView oc_fv = oc_cap.value.view();
                const CoastalSceneSegment sc_oc = segment_coastal_scene(oc_fv, seg_ai, ctx.mapper, true, resolve_patrol_beach_seg(ctx, seg_ai, true), false);
                Image oc_steer = extend_ocean_with_surf(
                    oc_fv, sc_oc.ocean.mask_small.view(), sc_oc.pier_mask_small.view());
                if (oc_steer.empty()) {
                    oc_steer = sc_oc.ocean.mask_small.clone();
                }
                oc_steer = coastal::CoastalContourTracker::apply_mobile_hud_mask(oc_steer.view(), ctx.mapper);
                const Close3DBoulderHit oc_b3d =
                    detect_close_3d_boulder_block(oc_fv, oc_steer.view(), sc_oc.pier_mask_small.view());
                if (detail::should_accept_tidal_bypass_ocean_turn(avoid_pier, sc_oc, oc_b3d, side)) {
                    detail::emit_info(
                        ctx, "浅滩凹湾轻绕前走遇水安全收步，保留内陆偏转角直接交回巡海");
                    return idx + 1;
                }
            }
        }
        if (rf == GuardWalkStatus::Done) {
            unwind_yaw();
            if (ctx.should_stop()) return 0;

            bool pre_off_lane_inland = false;
            if (avoid_pier) {
                auto pre_chk = ctx.frames->capture();
                if (!pre_chk.ok() || pre_chk.value.empty()) {
                    return 0;
                }
                const CoastalSceneSegment sc_pre = segment_coastal_scene(pre_chk.value.view(), seg_ai, ctx.mapper, true, resolve_patrol_beach_seg(ctx, seg_ai, true), false);
                const PierObstacleState pst_pre = analyze_pier_obstacle(sc_pre.pier_mask_small.view());
                if (!is_pier_clear_for_inland_bypass_success(pst_pre)) {
                    if (is_pier_guarded_walk_blocked(pst_pre)) {
                        step_off_pier_if_needed(pst_pre);
                        return 0;
                    }
                    // 第 1 阶前走完结仍见侧前木码头且内陆未受阻时深化至第 2 阶绕行；否则拒绝报成功并撤离。
                    if (idx + 1 < stage_limit && !inland_blocked_deep) {
                        continue;
                    }
                    step_off_pier_if_needed(pst_pre);
                    return 0;
                }
                const auto ca_pre = analyze_coastline(sc_pre.ocean.mask_small.view(), side, desired_offset_px);
                pre_off_lane_inland =
                    ca_pre.ocean_ratio < 0.14 || !ca_pre.steer_err_x_720.has_value() ||
                    (side == OceanSide::Left && *ca_pre.steer_err_x_720 < -85.0) ||
                    (side == OceanSide::Right && *ca_pre.steer_err_x_720 > 85.0);
            }

            bool need_seaward = (idx >= 1) || blind_bridge_mode || pre_off_lane_inland;
            if (!need_seaward && !avoid_pier) {
                if (auto chk = ctx.frames->capture(); chk.ok()) {
                    const CoastalSceneSegment sc_chk = segment_coastal_scene(chk.value.view(), seg_ai, ctx.mapper, true, resolve_patrol_beach_seg(ctx, seg_ai, true), false);
                    const auto ca_chk = analyze_coastline(sc_chk.ocean.mask_small.view(), side, desired_offset_px);
                    const bool off_lane_inland =
                        ca_chk.ocean_ratio < 0.14 || !ca_chk.steer_err_x_720.has_value() ||
                        (side == OceanSide::Left && *ca_chk.steer_err_x_720 < -85.0) ||
                        (side == OceanSide::Right && *ca_chk.steer_err_x_720 > 85.0);
                    if (off_lane_inland) need_seaward = true;
                }
            }
            if (need_seaward) {
                (void)return_seaward_after_bypass(ctx, stick, nav, side, desired_offset_px,
                                                  (idx >= 1) ? 2.8 : 1.6, seg_ai, 0.0, avoid_pier);
            }
            if (ctx.should_stop()) return 0;

            // avoid_pier==true 终检硬门禁：即便外海 oc=17..33% 清晰可见，只要仍处于甲板/禁区/侧前码头威胁下，
            // 严禁报「深内陆绕桥成功」，必须按失败撤离甲板！
            if (avoid_pier) {
                auto post_chk = ctx.frames->capture();
                if (!post_chk.ok() || post_chk.value.empty()) {
                    return 0;
                }
                const CoastalSceneSegment sc_post = segment_coastal_scene(post_chk.value.view(), seg_ai, ctx.mapper, true, resolve_patrol_beach_seg(ctx, seg_ai, true), false);
                const PierObstacleState pst_post = analyze_pier_obstacle(sc_post.pier_mask_small.view());
                if (!is_pier_clear_for_inland_bypass_success(pst_post)) {
                    step_off_pier_if_needed(pst_post);
                    return 0;
                }
            }
            return idx + 1;
        }
        if (inland_blocked_deep) return abort_and_recover();
    }
    return abort_and_recover();
}

} // namespace

namespace detail {

int run_inland_bypass_with_recovery_for_test(TaskContext& ctx,
                                             VirtualJoystick& stick,
                                             nav::NavSession& nav,
                                             OceanSide side,
                                             double desired_offset_px,
                                             int max_stages,
                                             double min_ocean_ratio,
                                             const CoastalSegmenterAI* seg_ai,
                                             bool continuous_sprint_active,
                                             bool avoid_pier) {
    return try_inland_bypass_with_recovery(ctx, stick, nav, side, desired_offset_px, max_stages,
                                           min_ocean_ratio, seg_ai, continuous_sprint_active, avoid_pier);
}

} // namespace detail

// ---- PetitCoastalFishing（2D 距离场等高线纯追踪 + 凹湾门控 + 远海返岸 + S-curve 掉头） ----

PatrolFishingResult run_coastal_fishing(TaskContext& ctx, const PatrolFishingConfig& cfg) {
    PatrolFishingResult res{};
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper) {
        res.ok = false;
        res.message = "缺少必要依赖";
        return res;
    }
    RouteMetrics route_metrics(ctx, "PetitCoastalFishing");
    RuntimeShotThrottle shot_throttle(RuntimeShotThrottle::kDefaultWindowS);

    if (custom_stop_is_unbounded(cfg.custom_stop, cfg.custom_target_catches, cfg.custom_max_duration_minutes)) {
        // 两项都填 0 是 UI 明确支持的「不限」，只提示不拒绝
        detail::emit_warn(ctx, "已启用自定义停止条件但未设置阈值，按不限执行（最长 1440 分钟）");
    }

    NetworkReconnectGuard net_guard{};
    // 入口只做 2 帧快速判定：不在主世界时绝不先推摇杆，否则登录/加载界面会被误触。
    {
        const double hud_deadline = ctx.clock->now_s() + 3.0;
        bool hud_ok = false;
        Image last_entry_frame;
        for (int i = 0; i < 2 && !hud_ok; ++i) {
            if (ctx.should_stop()) {
                res.ok = false;
                res.message = "已手动停止";
                return res;
            }
            auto cap = ctx.frames->capture();
            if (cap.ok() && !cap.value.empty()) {
                last_entry_frame = cap.value.clone();
                const ImageView fv = cap.value.view();
                // 入口先清理角落「跳过」（如沐雪季引导遮罩，右上角 HUD 会透出但触控被遮罩吞掉）与每日播报气泡。
                if (const auto skip_pt = find_corner_skip_button(ctx, fv); skip_pt.has_value()) {
                    detail::emit_info(ctx, "入口检测到引导/赛季遮罩「跳过」按钮，先点击跳过 (" +
                                               std::to_string(skip_pt->x) + "," + std::to_string(skip_pt->y) + ")");
                    (void)ctx.touch->click(skip_pt->x, skip_pt->y);
                    ctx.clock->sleep_s(0.65);
                    if (auto post = ctx.frames->capture();
                        post.ok() && !post.value.empty() && detail::is_main_world_hud(ctx, post.value.view())) {
                        hud_ok = true;
                        break;
                    }
                } else if (detail::is_main_world_hud(ctx, fv)) {
                    hud_ok = true;
                    break;
                }
                // 入口兼容每日播报（「鹊可」奶油气泡 / 每日星光播报）：若正好停在播报页，先点完再二次校验主世界 HUD。
                if (DialogueDetector::has_cream_bubble_body(fv, *ctx.mapper) ||
                    has_broadcast_ocr_keyword(ctx, fv)) {
                    detail::emit_info(ctx, "入口检测到每日播报/对话气泡，先自动点完退出后再校验主世界 HUD……");
                    (void)recover_from_accidental_dialogue(ctx, nullptr, 15.0, /*relock_pitch_after=*/false, &fv);
                    if (auto post = ctx.frames->capture();
                        post.ok() && !post.value.empty() && detail::is_main_world_hud(ctx, post.value.view())) {
                        hud_ok = true;
                        break;
                    }
                }
            }
            if (i == 0 && ctx.clock->now_s() < hud_deadline) {
                ctx.clock->sleep_s(std::min(0.35, hud_deadline - ctx.clock->now_s()));
            }
        }
        if (!hud_ok && !last_entry_frame.empty() && !ctx.should_stop()) {
            const auto nr = net_guard.check_and_recover(ctx, last_entry_frame.view(), nullptr, false);
            if (nr.recovered()) {
                hud_ok = true;
            } else if (!nr.ok_to_continue()) {
                res.ok = false;
                res.error_code = nr.error_code;
                if (nr.is_fatal()) {
                    res.interrupt_reason = "network_fatal";
                }
                res.message = nr.error_code.empty() ? nr.message : ("[" + nr.error_code + "] " + nr.message);
                return res;
            }
        }
        if (!hud_ok) {
            res.ok = false;
            res.message = "未进入主世界，请先运行「启动并进入星布谷地」";
            detail::emit_warn(ctx, res.message);
            return res;
        }
    }

    VirtualJoystick stick(*ctx.touch, *ctx.mapper, *ctx.clock);
    // S4 单一执行者停止保护：任意转镜/等待阶段命中 ctx.should_stop() 立即全触点释放并锁止，退出作用域自动解绑。
    struct ScopedStickStopProbe {
        VirtualJoystick& s;
        ScopedStickStopProbe(VirtualJoystick& stick_ref, const TaskContext& task_ctx) : s(stick_ref) {
            s.set_external_stop_probe([&task_ctx]() { return task_ctx.should_stop(); });
        }
        ~ScopedStickStopProbe() noexcept { s.set_external_stop_probe({}); }
    } stick_stop_probe(stick, ctx);
    VisionHysteresisGuard vision_hysteresis;
    vision_hysteresis.reset(ctx.clock->now_s());
    const bool use_map_enabled = cfg.effective_use_map();
    const bool eff_use_cached_map = cfg.effective_use_cached_map();
    const bool eff_auto_nav_to_coast = cfg.effective_auto_nav_to_coast();
    nav::NavSession nav;
    nav::NavSessionOptions nav_opt{};
    nav_opt.use_cached_map = eff_use_cached_map;
    nav_opt.island_id = cfg.island_id;
    nav_opt.auto_jump_on_prompt = cfg.auto_jump;
    nav_opt.unstuck.enable_visit_unstuck = cfg.enable_visit_unstuck;
    nav_opt.unstuck.visit_star_code = cfg.visit_star_code;
    // 纯海岸视觉模式（use_map=false）严禁接入大地图/缓存定位，保证全过程零开图。
    if (use_map_enabled) {
        (void)nav.try_attach(ctx, "coastal_fishing", nav_opt);
    }
    nav.set_auto_jump_on_prompt(cfg.auto_jump);
    nav::NavIdleGuard nav_idle_guard{&nav};
    // 开局俯视角锁定（保持 6 遍稳定压至顶俯视，避免后续轻抬头导致俯视角偏平；摇杆圆心校准复用主循环首帧 fv）。
    (void)lock_top_down_pitch(ctx, stick, 6);

    IlluminantCache illum(IlluminantCache::kDefaultRefreshIntervalS);
    detail::HudFootprintsClaimState fp_state{};
    const double start_t = ctx.clock->now_s();
    fp_state.configure_scheduler(cfg.footprints_schedule, start_t);
    FishingFunnel funnel{};
    ScopedFishingFunnelBinding funnel_bind(&funnel, "coastal");
    double coastal_find_t0 = start_t;
    double coastal_nav_sum_s = 0.0;
    int coastal_nav_steps = 0;
    const bool use_custom_stop = cfg.custom_stop;
    const int eff_max_catches = cfg.effective_max_catches();
    const double eff_patrol_minutes =
        use_custom_stop
            ? ((cfg.custom_max_duration_minutes > 0.0) ? cfg.custom_max_duration_minutes : kUnboundedStopMinutes)
            : cfg.patrol_minutes;
    const double deadline = start_t + std::max(1.0, eff_patrol_minutes * 60.0);
    const bool one_way = (cfg.patrol_mode == "one_way");
    const bool use_contour_2d = (cfg.shore_mode != "legacy_1d");
    // S3 紧贴海边基准：2D 模式默认收紧至 38px，紧贴深海边推进并减少干沙滩外漂。
    const double base_contour_offset =
        (cfg.contour_offset_px_720 <= 55.0) ? 38.0 : std::clamp(cfg.contour_offset_px_720, 38.0, 220.0);
    const double coast_track_offset =
        use_contour_2d ? base_contour_offset : std::min(std::clamp(cfg.offset_px_720, 38.0, 220.0), 95.0);
    petit::coastal::PatrolTrackerConfig tracker_cfg = petit::coastal::PatrolTrackerConfig::tight_shore();
    tracker_cfg.use_contour_2d = use_contour_2d;
    tracker_cfg.desired_offset_px_720 = coast_track_offset;
    tracker_cfg.legacy_offset_px_720 = coast_track_offset;
    tracker_cfg.tight_shore_offset_px_720 = coast_track_offset;
    petit::coastal::CoastalContourTracker coastal_tracker(tracker_cfg);
    bool logged_seg_source = false;
    // use_map=false 时强制关闭地图干预；use_map=true 时地图仅用于开局内陆返海，抵岸后交回纯视觉+ONNX 巡海。
    bool coast_patrol_use_map_nav = use_map_enabled && nav.active();
    double last_hb_t = start_t;
    double last_water_log_t = -1e9;
    double last_call_check_t = -1e9;
    double last_friend_popup_t = -1e9;
    double last_dlg_check_t = -1e9;
    double last_pitch_t = start_t;
    double last_lost_scan_t = -1e9;
    double last_raised_scan_t = -1e9;
    int low_raw_ocean_ticks = 0;
    bool auto_map_init_tried = false;
    auto side_cn = [](OceanSide sd) -> const char* {
        if (sd == OceanSide::Left) return "左侧";
        if (sd == OceanSide::Right) return "右侧";
        return "探测中";
    };
    const CoastalSegmenterAI* seg_ai =
        (cfg.use_onnx && ctx.coastal_ai != nullptr && ctx.coastal_ai->segmenter.ready())
            ? &ctx.coastal_ai->segmenter
            : nullptr;
    const FishDetectorOnnx* fish_ai =
        (cfg.use_onnx && ctx.coastal_ai != nullptr && ctx.coastal_ai->fish.ready())
            ? &ctx.coastal_ai->fish
            : nullptr;
    const bool has_reticle_ai =
        (cfg.use_onnx && ctx.coastal_ai != nullptr && ctx.coastal_ai->reticle.ready());
    const bool has_any_onnx = (seg_ai != nullptr || fish_ai != nullptr || has_reticle_ai);

    std::string pier_tuning_src;
    const PierBypassTuningConfig pier_tuning = resolve_effective_pier_tuning(cfg.pier_tuning, &pier_tuning_src);
    detail::emit_info(
        ctx, "木码头热更新参数已加载（来源=" + pier_tuning_src +
                 "）：tex=" + std::string(pier_tuning.texture_filter_enabled ? "1" : "0") +
                 "(thr=" + std::to_string(pier_tuning.texture_grad_thr) +
                 ",minRatio=" + std::to_string(static_cast<int>(std::lround(pier_tuning.texture_min_grad_ratio * 100.0))) +
                 "%,minArea=" + std::to_string(pier_tuning.texture_min_comp_area_720) +
                 ")，门限(ahead=" + std::to_string(pier_tuning.ahead_min_px / 1000) +
                 "k,total=" + std::to_string(pier_tuning.total_min_px / 1000) +
                 "k,feet=" + std::to_string(pier_tuning.eff_feet_min_px / 1000) +
                 "k)，绕行(p1=" + std::to_string(static_cast<int>(std::lround(pier_tuning.phase1_deadline_s))) +
                 "s/" + std::to_string(static_cast<int>(std::lround(pier_tuning.phase1_wide_deadline_s))) +
                 "s,p2=" + std::to_string(static_cast<int>(std::lround(pier_tuning.phase2_deadline_s))) +
                 "s/" + std::to_string(static_cast<int>(std::lround(pier_tuning.phase2_wide_deadline_s))) + "s)");

    const std::string dur_note =
        (use_custom_stop && cfg.custom_max_duration_minutes <= 0.0)
            ? std::string("不限")
            : (std::to_string(static_cast<int>(std::lround(eff_patrol_minutes))) + "分钟");
    detail::emit_info(ctx, (cfg.patrol_only ? std::string("开始海岸纯巡逻测试（不钓鱼）：模式=")
                                            : std::string("开始海岸巡海钓鱼：模式=")) +
                               std::string(one_way ? "单程" : "往返") +
                               "，岸线=" + std::string(use_contour_2d ? "2D等高线" : "1D扫描线") +
                               "，时长=" + dur_note +
                               "，目标=" + (cfg.patrol_only
                                                ? std::string("纯巡逻")
                                                : (eff_max_catches > 0 ? (std::to_string(eff_max_catches) + "条")
                                                                       : std::string("不限"))) +
                               "，地图=" + std::string(use_map_enabled ? "开" : "关(纯海岸视觉)") +
                               "，ONNX=" + std::string(has_any_onnx ? "就绪" : "纯视觉") +
                               (has_any_onnx
                                    ? ("(seg=" + std::string(seg_ai ? "1" : "0") +
                                       ",fish=" + std::string(fish_ai ? "1" : "0") +
                                       ",reticle=" + std::string(has_reticle_ai ? "1" : "0") + ")")
                                    : std::string()) +
                               " + 跑步=" +
                               std::string(cfg.effective_sprint_mode() == PatrolSprintMode::Smart
                                               ? "智能疾跑"
                                               : (cfg.effective_sprint_mode() == PatrolSprintMode::Always
                                                      ? "持续疾跑"
                                                      : "不疾跑")) +
                               (cfg.effective_auto_claim_footprints()
                                    ? (" + 自动领足迹=" + fp_state.scheduler.describe_policy_cn())
                                    : " + 自动领足迹=关") +
                               (cfg.effective_no_catch_stop_seconds() > 0
                                    ? (" + 无鱼获停止=" + std::to_string(cfg.no_catch_stop_minutes) + "min")
                                    : std::string()));

    PatrolSessionStats session_stats{"coastal_fishing", "coastal", {}, start_t, 0, 0, 0};
    bool session_interrupted = false;
    bool network_fatal_triggered = false;
    const int eff_no_catch_s = cfg.effective_no_catch_stop_seconds();
    CoastalNoCatchTimer no_catch_timer;
    no_catch_timer.start(start_t, static_cast<double>(eff_no_catch_s));
    detail::NoCatchAlertTracker no_catch_alert("coastal_fishing", "coastal");
    if (!cfg.patrol_only) {
        no_catch_alert.start(start_t, route_metrics.paused_s());
    }
    bool visit_reset_used_since_catch = false;
    int resupplies_done = 0;
    detail::FishSessionMetricGuard session_guard(
        ctx, "coastal_fishing", "coastal", start_t, [&]() {
            detail::FishSessionEndMetric m{};
            m.interrupt_reason = res.interrupt_reason;
            m.casts = res.casts_attempted;
            m.catches = res.total_catches;
            m.radiant_catches = res.radiant_catches;
            m.new_catches = res.new_catches;
            m.red_events = res.red_events;
            m.eats = res.eat_attempts;
            m.escaped = session_stats.escaped;
            m.bite_timeouts = session_stats.bite_timeouts;
            m.reel_timeouts = session_stats.reel_timeouts;
            m.timeouts = session_stats.timeouts();
            return m;
        });
    session_stats.session_id = session_guard.session_id();
    {
        detail::FishSessionStrategyMeta strategy_meta{};
        strategy_meta.target_quality = cfg.target_quality;
        strategy_meta.cast_strategy = detail::cast_strategy_wire_name(cfg.cast_strategy);
        session_guard.set_strategy_meta(std::move(strategy_meta));
    }

    OceanSide side = OceanSide::None;
    bool startup_joy_calibrated = false;
    bool startup_coast_checked = false;
    bool startup_rod_checked = false;
    bool startup_memo_checked = false;
    bool startup_fp_checked = false;
    double last_fp_poll_t = start_t;
    double last_rod_equip_t = -1e9;
    int rod_equip_fail_streak = 0;
    // 海面方向丢失后的原地扫海冷却、连续未命中计数与首次失海时刻（无地图模式下有界折返探海后优雅止损，防无限转圈）。
    double last_side_scan_t = -1e9;
    double unknown_side_first_lost_t = -1e9;
    int unknown_side_scan_fails = 0;
    bool lost_coast_stop_retry_used = false;
    OceanSide last_known_side = OceanSide::None;
    std::optional<double> prev_ahead_x;
    std::optional<double> smoothed_bearing_deg;
    std::optional<double> prev_raw_bearing_deg;
    std::optional<double> prev_raw_ocean_dist_px;
    double last_smart_slowdown_t = -1e9;
    double last_pier_brake_t = -1e9;
    petit::coastal::CoastalCruiseYawConfig cruise_yaw_cfg{};
    cruise_yaw_cfg.collider_slide_mode = true;
    cruise_yaw_cfg.slide_target_dist_px = 36.0;
    cruise_yaw_cfg.slide_grazing_max_rad = 0.14;
    cruise_yaw_cfg.slide_inland_relief_max_rad = 0.14;
    cruise_yaw_cfg.slide_corridor_relief_thr = 0.40;
    cruise_yaw_cfg.ocean_ratio_min_target = 0.36;
    cruise_yaw_cfg.ocean_ratio_max_target = 0.50;
    cruise_yaw_cfg.ocean_ratio_low_gain = 165.0;
    cruise_yaw_cfg.ocean_ratio_low_max_deg = 38.0;
    cruise_yaw_cfg.ocean_ratio_high_gain = 42.0;
    cruise_yaw_cfg.ocean_ratio_high_max_deg = 10.0;
    cruise_yaw_cfg.ocean_guard_low_ratio = 0.28;
    cruise_yaw_cfg.ocean_guard_hard_inland_px = 0.0;
    cruise_yaw_cfg.ocean_guard_soft_inland_px = 14.0;
    cruise_yaw_cfg.dist_yaw_gain = 0.19;
    cruise_yaw_cfg.dist_yaw_max_deg = 22.0;
    cruise_yaw_cfg.preview_ff_gain = 0.24;
    cruise_yaw_cfg.preview_ff_max_deg = 16.0;
    cruise_yaw_cfg.corridor_water_threshold = 0.38;
    cruise_yaw_cfg.corridor_inland_gain = 34.0;
    cruise_yaw_cfg.corridor_inland_max_deg = 12.0;
    cruise_yaw_cfg.kp_cruise_px_per_deg = 1.28;
    cruise_yaw_cfg.kp_curve_px_per_deg = 1.60;
    cruise_yaw_cfg.kp_converge_px_per_deg = 0.95;
    cruise_yaw_cfg.max_step_px = 44.0;
    cruise_yaw_cfg.max_step_urgent_px = 64.0;
    cruise_yaw_cfg.max_delta_px = 22.0;
    cruise_yaw_cfg.max_delta_urgent_px = 32.0;
    petit::coastal::CoastalCruiseYawController cruise_yaw_ctrl(cruise_yaw_cfg);
    petit::coastal::FalseLostSeaConfirmGate false_lost_gate;
    petit::coastal::TopDownPitchGuard pitch_guard;
    double last_inland_uturn_t = -1e9;
    petit::coastal::CruiseFailGuard cruise_fail_guard;
    int consecutive_idle_reseat_fails = 0;
    PETIT_IF_DEBUG(double last_patrol_telemetry_log_t = -1e9;);
    petit::coastal::PureYawEdgePDController pure_yaw_pd;
    double last_pure_yaw_t = -1e9;
    int corner_slide_streak = 0;
    double last_corner_slide_t = -1e9;
    int beach_guard_streak = 0;
    double last_steer_input = 0.0;
    double contour_bump_boost_until = -1e9;
    double glide_until = -1e9;
    int lost_coast_streak = 0;
    int inland_grass_visit_streak = 0;
    double last_real_ocean_t = -1e9;
    int boulder_streak = 0;
    double close_boulder_sec = 0.0;
    int boulder_miss_grace = 0;
    int tidal_coral_dodge_streak = 0;
    double last_tidal_coral_dodge_t = -1e9;
    int pier_bypass_fail_streak = 0;
    double last_pier_bypass_fail_t = -1e9;
    double last_boulder_eval_t = start_t;
    double last_boulder_pressure_t = -1e9;
    bool last_step_had_fwd_scroll = false;
    double last_orb_real_progress_t = -1e9;
    bool progress_since_last_bg = false;
    int shallow_reject_streak = 0;
    double shallow_patrol_sec = 0.0;
    // 进入浅滩时的抛竿计数基线：只要这期间抛出过竿就说明浅滩能钓，不赶人。
    int shallow_baseline_casts = res.casts_attempted;
    // 沙滩守护：离最近水域超过 55px 且前方无水时禁止继续前进，
    // 只允许已带预算上限的内陆绕障短暂例外。
    double beach_guard_cooldown_until = -1e9;
    double last_shallow_eval_t = start_t;
    int turn_in_place_ticks = 0;
    double turn_in_place_yaw_accum_dx = 0.0;
    int pivot_sign_flips = 0;
    int last_pivot_sign = 0;
    double last_pivot_t = -1e9;
    int wall_stick_ticks = 0;
    // 会话级持续疾跑闭环状态（严禁使用 static thread_local 跨会话串态）。
    struct ContinuousSprintState {
        bool needs_rearm = true;
        std::uint64_t last_hold_gen = 0;
        double last_tap_s = -1e9;
        double last_sprint_tap_s = -1e9;
        bool last_visual_sprinting = false;
        bool fired_in_current_hold = false;
        int tap_count = 0;
        int same_gen_dark_taps = 0;
        int consecutive_blind_reseats = 0;
        double blind_reseat_cooldown_until = -1e9;
    };
    ContinuousSprintState sprint_state{};
    constexpr double kSprintMinOuterRatio = 0.96;
    constexpr double kSprintFullHoldSettleS = 0.10;
    constexpr double kSprintTapDebounceS = 0.55;
    constexpr int kSprintMaxDarkTapsPerGen = 4;
    constexpr int kSprintMaxConsecutiveBlindReseats = 2;
    constexpr double kSprintBlindReseatCooldownS = 8.0;
    int pier_seen_ticks = 0;
    int small_dock_hit_count = 0;
    double small_dock_window_start_t = -1e9;
    int pier_under_feet_streak = 0;
    int coastal_fish_confirm_streak = 0;
    std::optional<Point> coastal_fish_confirm_pt;
    double pier_bypass_cooldown_until = -1e9;
    double pier_post_uturn_grace_until = -1e9;
    bool pier_cooldown_from_failure = false;
    detail::DockTrapFailureWindow dock_trap_failures;
    double post_pier_return_until = -1e9;
    int stall_ticks = 0;
    int joy_zero_shift_ticks = 0;
    bool joy_reseated_since_move = false;
    bool place_reseated_since_progress = false;
    double place_reseat_wall_t = -1e9;
    int post_reseat_fwd_count = 0;
    int idle_joy_streak = 0;
    int idle_joy_reseat_streak = 0;
    double idle_joy_cooldown_until = -1e9;
    double unconfirmed_walk_s = 0.0;
    double unconfirmed_post_reseat_s = 0.0;
    bool unconfirmed_reseated = false;
    double last_scene_motion = 99.0;
    double last_land_shift = 99.0;
    double last_land_mad = 99.0;
    bool last_land_ok = false;
    int bypass_stage = 0;
    double last_motion_t = start_t;
    double last_confirmed_fwd_progress_t = start_t;
    double last_turn_t = -1e9;
    double walk_yaw_accum_dx = 0.0;
    bool prev_frame_refreshed_this_tick = false;
    double walk_time_s = 0.0;
    double last_inland_nudge_walk_s = -1e9;
    int quick_stall_streak = 0;
    double last_stall_walk_s = -1e9;
    bool prev_tick_walked = false;
    double prev_tick_t = start_t;
    int short_turns = 0;
    struct PlaceHistorySample {
        double walk_time = 0.0;
        double wall_time = 0.0;
        ShoreFeatures feat;
    };
    std::vector<PlaceHistorySample> place_history;
    // 沙滩守护滑动窗口回切历史：捕捉「顶斜岩壁滑向内陆 -> 向海回切成功 -> 再次冲回岩壁」高频原地死锁。
    struct BeachGuardEvent {
        double wall_time = 0.0;
        double walk_time = 0.0;
        double pre_dist_px = 0.0;
        bool near_boulder = false;
        ShoreFeatures anchor_feat;
    };
    std::vector<BeachGuardEvent> beach_guard_history;
    double last_place_sample_walk = -1e9;
    bool place_warned = false;
    double stall_grace_until = start_t;
    Image prev_frame;
    Image last_tick_frame;
    NavMotionTracker nav_trk;
    nav_trk.init(nav, start_t);
    std::optional<Point> exclude_xy;
    RouteRecastTracker route_recast;
    double last_map_nav_coast_t = -1e9;
    // 地图返海连续失败是重启/掉线的硬信号；单次失败仍保留 20s 冷却恢复机会。
    int map_nav_fail_streak = 0;
    bool map_nav_disabled = !use_map_enabled;
    bool map_nav_fatal = false;
    double hud_missing_since = -1.0;
    double hud_no_ocean_since = -1.0;
    double last_hud_net_check_t = -1e9;

    enum class MapCoastNavOutcome { NotRun, RanNotArrived, RanArrived };
    // 统一地图返海寻路：当周围视野确实找不到海面时（而非仅轻度拐弯），直接调用离线岛图 A* + 实时 M 图外海方位兜底
    // 走回开阔海滩，避免在内陆/草地/悬崖盲目原地 360° 四处乱转；抵岸后立刻锁俯视并交回纯视觉+ONNX 巡海。
    auto record_map_nav_outcome = [&](MapCoastNavOutcome outcome) {
        if (outcome == MapCoastNavOutcome::NotRun || ctx.should_stop()) return;
        if (outcome == MapCoastNavOutcome::RanArrived) {
            map_nav_fail_streak = 0;
            return;
        }
        ++map_nav_fail_streak;
        // 阈值原来是 2，但真机上「缓存岛图死算到达岸格但实拍未见海面」很常见：
        // 雪地/沙滩/冬季浅色水都会让 map 包算出一个假岸点，连拉黑两个就凑满 2 次，
        // 于是整轮被当成「游戏重启」终结（实测 21 分钟 13 条就断在这里）。
        // 地图只是辅助手段，它失败不等于游戏掉了：给足 4 次机会，期间继续靠纯视觉巡海。
        if (map_nav_fail_streak < 2) {
            detail::emit_warn(ctx, "地图返海未抵达（第 " + std::to_string(map_nav_fail_streak) +
                                       " 次），保留 20s 冷却后再试一次");
            return;
        }
        // 连续 4 次都给出站人看不到海的岸点，说明这份离线岛图在当前区域不可信
        // （雪地/码头/冬季浅色水反复命中假岸）。继续用只会把时间耗在来回寻路上。
        // 本局停用地图导航降级到纯视觉寻海；真正的掉线另有判据（连续 90s 无 HUD 且视野无深海）。
        map_nav_disabled = true;
        map_nav_fail_streak = 0;
        detail::emit_warn(ctx, "地图返海连续 2 次未见海面，本局停用地图导航，改纯视觉寻海");
    };

    RouteMetrics::Span cruise_time;
    bool cruise_active = false;
    const auto stop_cruise_timing = [&](RouteResult outcome = RouteResult::Ok) {
        cruise_time.finish(ctx.should_stop() ? RouteResult::Cancelled : outcome);
        cruise_active = false;
    };
    const auto observed_cruise = [&](auto&& drive) {
        const double nav_t0 = ctx.clock->now_s();
        auto attempt = !cruise_active ? route_metrics.measure(RoutePhase::Navigation) : RouteMetrics::Span{};
        const bool commanded = drive();
        coastal_nav_sum_s += std::max(0.0, ctx.clock->now_s() - nav_t0);
        ++coastal_nav_steps;
        if (!commanded) {
            attempt.dismiss();
            stop_cruise_timing(RouteResult::Failed);
        } else if (!cruise_active && stick.is_moving()) {
            cruise_time = std::move(attempt);
            cruise_active = true;
        } else if (!cruise_active) {
            attempt.finish(ctx.should_stop() ? RouteResult::Cancelled : RouteResult::Ok);
        } else if (!stick.is_moving()) {
            stop_cruise_timing();
        }
        return commanded;
    };

    auto run_map_nav_to_coast = [&](const char* reason_msg, bool ignore_cooldown = false) -> MapCoastNavOutcome {
        const double now_nav = ctx.clock->now_s();
        if (!use_map_enabled || map_nav_disabled) return MapCoastNavOutcome::NotRun;
        if (!eff_auto_nav_to_coast || cfg.patrol_minutes < 0.10 || ctx.should_stop()) {
            return MapCoastNavOutcome::NotRun;
        }
        if (!ignore_cooldown && (now_nav - last_map_nav_coast_t) < 45.0) {
            return MapCoastNavOutcome::NotRun;
        }
        const double rem_s = std::max(0.0, deadline - now_nav);
        if (rem_s < 8.0) {
            return MapCoastNavOutcome::NotRun;
        }
        last_map_nav_coast_t = now_nav;
        stop_cruise_timing();
        stick.release_move();
        nav_trk.flush_yaw();
        bool touched_world = false;
        if (eff_use_cached_map && !nav.active()) {
            touched_world = true;
            (void)ensure_island_map_ready(
                ctx, nav, "coastal_fishing", nav_opt, /*require_valid_ocean=*/true, &auto_map_init_tried);
        }
        const double coast_timeout_s = std::min(80.0, std::max(8.0, rem_s * 0.55));
        const bool allow_m_fallback = (cfg.patrol_minutes >= 0.50);
        if (!nav.active() && !allow_m_fallback) {
            const MapCoastNavOutcome early =
                touched_world ? MapCoastNavOutcome::RanNotArrived : MapCoastNavOutcome::NotRun;
            record_map_nav_outcome(early);
            return early;
        }
        detail::emit_info(ctx, reason_msg);
        auto navigation_timing = route_metrics.measure(RoutePhase::Navigation);
        const double map_nav_t0 = ctx.clock->now_s();
        const auto cn = nav.navigate_to_coast(ctx, stick, coast_timeout_s, allow_m_fallback);
        const double map_nav_s = std::max(0.0, ctx.clock->now_s() - map_nav_t0);
        funnel.record_stage_s(FunnelStage::PatrolNav, map_nav_s);
        PETIT_DBG_LOG(ctx, "[TELEM][NAV] algo=coastal mode=map_nav ms=" +
                               std::to_string(static_cast<int>(std::lround(map_nav_s * 1000.0))) +
                               " arrived=" + std::to_string(cn.arrived ? 1 : 0));
        navigation_timing.finish(ctx.should_stop() ? RouteResult::Cancelled
                                                   : (cn.arrived ? RouteResult::Ok : RouteResult::Failed));
        detail::emit_info(ctx, cn.arrived ? "地图寻路已返回海岸，切回纯视觉+ONNX 巡海算法"
                                          : ("地图寻路返海未完全到位：" + cn.message));
        (void)lock_top_down_pitch(ctx, stick, 4);
        const double after_t = ctx.clock->now_s();
        last_pitch_t = after_t;
        last_map_nav_coast_t = after_t;
        prev_frame = {};
        place_history.clear();
        place_warned = false;
        place_reseated_since_progress = false;
        place_reseat_wall_t = -1e9;
        post_reseat_fwd_count = 0;
        lost_coast_streak = 0;
        low_raw_ocean_ticks = 0;
        stall_ticks = 0;
        boulder_streak = 0;
        close_boulder_sec = 0.0;
        boulder_miss_grace = 0;
        last_boulder_pressure_t = -1e9;
        last_step_had_fwd_scroll = false;
        last_orb_real_progress_t = -1e9;
        progress_since_last_bg = false;
        turn_in_place_ticks = 0;
        glide_until = -1e9;
        stall_grace_until = after_t + 2.0;
        prev_ahead_x.reset();
        smoothed_bearing_deg.reset();
        cruise_yaw_ctrl.reset();
        beach_guard_streak = 0;
        beach_guard_history.clear();
        unknown_side_scan_fails = 0;
        side = OceanSide::None;
        if (auto post_cap = ctx.frames->capture(); post_cap.ok() && !post_cap.value.empty()) {
            const auto post_sc = segment_coastal_scene(post_cap.value.view(), seg_ai, ctx.mapper, cfg.use_onnx, resolve_patrol_beach_seg(ctx, seg_ai, cfg.use_onnx), false);
            const ImageView deep_v =
                post_sc.raw_deep_mask_small.empty() ? post_sc.ocean.mask_small.view() : post_sc.raw_deep_mask_small.view();
            const OceanSide post_side = detect_ocean_side(deep_v);
            if (post_sc.raw_deep_ocean_ratio >= 0.05 && post_side != OceanSide::None) {
                side = post_side;
            }
        }
        coastal_tracker.reset(side);
        coast_patrol_use_map_nav = false;
        nav_trk.reset(after_t);
        const MapCoastNavOutcome outcome =
            (cn.arrived || side != OceanSide::None) ? MapCoastNavOutcome::RanArrived
                                                    : MapCoastNavOutcome::RanNotArrived;
        record_map_nav_outcome(outcome);
        return outcome;
    };

    // 轻量加载/过场黑屏白屏判定：仅在非主世界 HUD 时用于从无鱼获计时器中剔除加载耗时。
    auto is_loading_transition_frame = [](const ImageView& fv) -> bool {
        if (fv.empty() || fv.width() <= 0 || fv.height() <= 0) return true;
        const int step = std::max(4, std::min(fv.width(), fv.height()) / 60);
        const int ch = fv.channels();
        int total = 0;
        int black_cnt = 0;
        int white_cnt = 0;
        for (int y = 0; y < fv.height(); y += step) {
            const std::uint8_t* row = fv.row(y);
            for (int x = 0; x < fv.width(); x += step) {
                const std::uint8_t* p = row + static_cast<std::size_t>(x) * static_cast<std::size_t>(ch);
                if (ch >= 3) {
                    if (p[0] <= 18 && p[1] <= 18 && p[2] <= 18) ++black_cnt;
                    if (p[0] >= 238 && p[1] >= 238 && p[2] >= 238) ++white_cnt;
                } else {
                    if (p[0] <= 18) ++black_cnt;
                    if (p[0] >= 238) ++white_cnt;
                }
                ++total;
            }
        }
        if (total <= 0) return true;
        const double b_ratio = static_cast<double>(black_cnt) / static_cast<double>(total);
        const double w_ratio = static_cast<double>(white_cnt) / static_cast<double>(total);
        return b_ratio >= 0.72 || w_ratio >= 0.72;
    };

    auto safe_stow_rod_for_abort = [&](const ImageView* latest_frame = nullptr) {
        stop_cruise_timing();
        stick.release_all(TouchReleaseReason::Interact);
        if (cfg.patrol_only || ctx.should_stop()) return;
        if (latest_frame != nullptr && !latest_frame->empty()) {
            (void)detail::stow_rod_if_equipped(ctx, *latest_frame);
            return;
        }
        if (auto c = ctx.frames->capture(); c.ok() && !c.value.empty()) {
            (void)detail::stow_rod_if_equipped(ctx, c.value.view());
        }
    };

    enum class CoastalVisitResetOutcome {
        Unavailable,
        QuotaExhausted,
        Stopped,
        GoalReached,
        RecoveryFailed,
        CoastNotFoundAfterReset,
        RecoveredToCoast,
    };

    // 开局寻岸失败、巡逻中丢海、误入内陆草地与无鱼获超时共享 VisitUnstuck 访问好友自动回码头复位
    //（钓鱼模式上鱼后恢复额度；纯巡逻模式冷却 90s 自动恢复额度）。
    double last_visit_reset_t = -1e9;
    auto try_coastal_visit_reset = [&](const char* trigger_label,
                                       bool reset_no_catch_after) -> CoastalVisitResetOutcome {
        if (!cfg.patrol_only && eff_max_catches > 0 && res.total_catches >= eff_max_catches) {
            return CoastalVisitResetOutcome::GoalReached;
        }
        if (ctx.clock->now_s() >= deadline) {
            return CoastalVisitResetOutcome::GoalReached;
        }
        if (ctx.should_stop()) {
            return CoastalVisitResetOutcome::Stopped;
        }
        if (!cfg.enable_visit_unstuck) {
            return CoastalVisitResetOutcome::Unavailable;
        }
        if (cfg.patrol_only) {
            if ((ctx.clock->now_s() - last_visit_reset_t) < 90.0) {
                return CoastalVisitResetOutcome::QuotaExhausted;
            }
        } else if (visit_reset_used_since_catch) {
            return CoastalVisitResetOutcome::QuotaExhausted;
        }

        dock_trap_failures.reset();
        auto nc_pause = no_catch_timer.pause_scope(ctx.clock);
        stop_cruise_timing();
        stick.release_all(TouchReleaseReason::Interact);
        nav_trk.flush_yaw();
        detail::emit_warn(ctx, std::string("海岸巡逻触发深度脱卡拜访回家复位（原因：") + trigger_label +
                                   "），本段共享 1 次复位额度，上鱼后恢复……");

        nav::UnstuckConfig vcfg{};
        vcfg.enable_visit_unstuck = true;
        vcfg.visit_star_code = cfg.visit_star_code;
        vcfg.max_attempts = 1;
        vcfg.cooldown_s = 0.0;
        nav::UnstuckState vstate{};
        const UnstuckResult ur =
            try_unstuck_recovery(ctx, &stick, nav.active() ? &nav : nullptr, vcfg, vstate);

        if (ctx.should_stop()) {
            return CoastalVisitResetOutcome::Stopped;
        }
        if (ctx.clock->now_s() >= deadline) {
            return CoastalVisitResetOutcome::GoalReached;
        }
        if (!ur.recovered) {
            // 拜访失败时仅施加 30s 短退避，不永久烧毁单段额度，避免偶发 UI 漏点导致永远无法回家。
            last_visit_reset_t = ctx.clock->now_s() - 60.0;
            detail::emit_warn(ctx, "拜访回家复位未能完成：" + ur.message);
            return CoastalVisitResetOutcome::RecoveryFailed;
        }
        visit_reset_used_since_catch = true;
        last_visit_reset_t = ctx.clock->now_s();

        // 拜访回家重生后重新锁俯视、清空旧追踪状态并重新寻岸（必要时再走一次地图返海）。
        (void)lock_top_down_pitch(ctx, stick, 4);
        side = OceanSide::None;
        unknown_side_scan_fails = 0;
        unknown_side_first_lost_t = -1e9;
        lost_coast_streak = 0;
        map_nav_disabled = !use_map_enabled;
        map_nav_fail_streak = 0;
        hud_missing_since = -1.0;
        hud_no_ocean_since = -1.0;
        prev_frame = {};
        place_history.clear();
        beach_guard_history.clear();
        prev_ahead_x.reset();
        smoothed_bearing_deg.reset();
        cruise_yaw_ctrl.reset();

        if (!ctx.should_stop() && ctx.clock->now_s() < deadline) {
            if (auto pc = ctx.frames->capture(); pc.ok() && !pc.value.empty()) {
                const ImageView pfv = pc.value.view();
                if (ctx.hud_probe && !ctx.hud_probe->is_rod_equipped(pfv, *ctx.mapper)) {
                    (void)detail::ensure_rod_equipped(ctx, pfv);
                }
                const CoastalSceneSegment psc = segment_coastal_scene(
                    pfv, seg_ai, ctx.mapper, cfg.use_onnx,
                    resolve_patrol_beach_seg(ctx, seg_ai, cfg.use_onnx), false);
                const ImageView p_deep = psc.raw_deep_mask_small.empty()
                                             ? psc.ocean.mask_small.view()
                                             : psc.raw_deep_mask_small.view();
                if (psc.ocean.ocean_ratio >= 0.06 || psc.raw_deep_ocean_ratio >= 0.045) {
                    side = detect_ocean_side(p_deep);
                    if (side == OceanSide::None) {
                        side = detect_ocean_side(psc.ocean.mask_small.view());
                    }
                }
            }
        }
        if (side == OceanSide::None && !ctx.should_stop() && ctx.clock->now_s() < deadline) {
            OceanSide scanned = OceanSide::None;
            if (scan_360_in_place(ctx, stick, nav, deadline, /*raised=*/false, scanned, coast_track_offset, seg_ai) ||
                (!ctx.should_stop() && ctx.clock->now_s() < deadline &&
                 scan_360_in_place(ctx, stick, nav, deadline, /*raised=*/true, scanned, coast_track_offset, seg_ai))) {
                side = scanned;
            }
        }
        if (side == OceanSide::None && use_map_enabled && eff_auto_nav_to_coast &&
            !ctx.should_stop() && ctx.clock->now_s() < deadline) {
            (void)run_map_nav_to_coast("拜访回家复位后使用地图寻路返回海岸……", /*ignore_cooldown=*/true);
            if (side == OceanSide::None && !ctx.should_stop() && ctx.clock->now_s() < deadline) {
                OceanSide scanned = OceanSide::None;
                if (scan_360_in_place(ctx, stick, nav, deadline, /*raised=*/true, scanned, coast_track_offset, seg_ai)) {
                    side = scanned;
                }
            }
        }

        if (ctx.should_stop()) {
            return CoastalVisitResetOutcome::Stopped;
        }
        if (ctx.clock->now_s() >= deadline) {
            return CoastalVisitResetOutcome::GoalReached;
        }
        if (side == OceanSide::None) {
            detail::emit_warn(ctx, "拜访回家复位后仍未重新定位到海岸");
            return CoastalVisitResetOutcome::CoastNotFoundAfterReset;
        }

        const double recovered_t = ctx.clock->now_s();
        last_known_side = side;
        coastal_tracker.reset(side);
        coast_patrol_use_map_nav = false;
        last_pitch_t = recovered_t;
        stall_grace_until = recovered_t + 2.0;
        if (nav.active()) nav_trk.reset(recovered_t);
        // 必须先在 pause_depth_>0 期间吸收内部 try_unstuck_recovery 累加的 route_metrics.paused_s()，
        // 再结束本地暂停作用域，防止脱卡时长被双重扣减。
        no_catch_timer.sync_external_paused_total(route_metrics.paused_s());
        nc_pause.resume(recovered_t);
        if (reset_no_catch_after || no_catch_timer.expired(recovered_t)) {
            no_catch_timer.reset(recovered_t);
            detail::emit_info(ctx, std::string("拜访回家复位并重新锁定海岸（海面在") + side_cn(side) +
                                       "），无鱼获计时已重置，继续巡海钓鱼");
        } else {
            detail::emit_info(ctx, std::string("拜访回家复位并重新锁定海岸（海面在") + side_cn(side) +
                                       "），继续巡海钓鱼");
        }
        return CoastalVisitResetOutcome::RecoveredToCoast;
    };

    enum class NoCatchCheckOutcome { Continue, Recovered, StopGoal, StopAbort };

    auto check_no_catch_timeout = [&](const ImageView* latest_frame = nullptr) -> NoCatchCheckOutcome {
        no_catch_timer.sync_external_paused_total(route_metrics.paused_s());
        if (cfg.patrol_only || !no_catch_timer.enabled()) {
            return NoCatchCheckOutcome::Continue;
        }
        // 目标优先原则：达到目标上鱼数或总时长时优先按正常完成收尾，绝不误判为无鱼获异常失败。
        if (eff_max_catches > 0 && res.total_catches >= eff_max_catches) {
            res.message = "已达目标上鱼数（" + std::to_string(res.total_catches) + " 条）";
            detail::emit_info(ctx, "已满足停止条件（" + res.message + "），海岸巡海钓鱼安全收尾");
            return NoCatchCheckOutcome::StopGoal;
        }
        const double now_nc = ctx.clock->now_s();
        if (now_nc >= deadline) {
            return NoCatchCheckOutcome::StopGoal;
        }
        if (!no_catch_timer.expired(now_nc)) {
            return NoCatchCheckOutcome::Continue;
        }

        const auto vr = try_coastal_visit_reset("连续无鱼获超时", /*reset_no_catch_after=*/true);
        if (vr == CoastalVisitResetOutcome::RecoveredToCoast) {
            return NoCatchCheckOutcome::Recovered;
        }
        if (vr == CoastalVisitResetOutcome::GoalReached) {
            return NoCatchCheckOutcome::StopGoal;
        }
        if (vr == CoastalVisitResetOutcome::Stopped) {
            return NoCatchCheckOutcome::StopAbort;
        }

        safe_stow_rod_for_abort(latest_frame);
        res.ok = false;
        session_interrupted = true;
        if (vr == CoastalVisitResetOutcome::RecoveryFailed) {
            res.error_code = "VISIT_RECOVERY_FAILED";
            res.interrupt_reason = "visit_recovery_failed";
            res.message = "海岸巡逻自动钓鱼异常停止：连续 " + std::to_string(cfg.no_catch_stop_minutes) +
                          " 分钟未有鱼获且拜访回家复位失败";
        } else if (vr == CoastalVisitResetOutcome::CoastNotFoundAfterReset) {
            res.error_code = "COAST_SEARCH_FAILED";
            res.interrupt_reason = "coast_search_failed";
            res.message = "海岸巡逻自动钓鱼异常停止：连续 " + std::to_string(cfg.no_catch_stop_minutes) +
                          " 分钟未有鱼获，拜访回家复位后未找到海岸";
        } else {
            res.error_code = "NO_CATCH_TIMEOUT";
            res.interrupt_reason = "no_catch_timeout";
            res.message = "海岸巡逻自动钓鱼异常停止：连续 " + std::to_string(cfg.no_catch_stop_minutes) +
                          " 分钟未有鱼获" + (visit_reset_used_since_catch ? "（已复位一次）" : "");
        }
        detail::emit_warn(ctx, res.message);
        return NoCatchCheckOutcome::StopAbort;
    };

    // 大码头甲板自动脱困状态机（与岸边窄小木桥绕行分流；纯决策逻辑在 large_dock_escape.cpp）：
    // 1. 高视角 8 向环扫选出“背海朝陆”出口（取消木栈道大额扣分，草地/陆侧改为加分）；
    // 2. 关停遇海/遇木板早停，长步推进 + 顶栏杆自适应滑墙；
    // 3. 严格以脚下木板像素清零作为脱困验收，离板后再归岸重锁海岸。
    auto try_escape_large_harbor_dock = [&](bool startup_land_veto, bool require_dock_confirm) -> coastal::LargeDockEscapeStatus {
        if (ctx.should_stop() || (deadline - ctx.clock->now_s()) < 3.0) {
            return coastal::LargeDockEscapeStatus::Stopped;
        }
        const OceanSide fallback_side = (side != OceanSide::None)
                                            ? side
                                            : ((last_known_side != OceanSide::None) ? last_known_side : OceanSide::Right);
        auto make_sample = [](const CoastalSceneSegment& seg, const PierObstacleState& pst) -> coastal::LargeDockScanSample {
            return coastal::LargeDockScanSample{
                .ocean_ratio = seg.ocean.ocean_ratio,
                .raw_deep_ocean_ratio = seg.raw_deep_ocean_ratio,
                .inland_grass_ratio = seg.inland_grass_ratio,
                .inland_snow_ratio = seg.inland_snow_ratio,
                .under_feet_px = pst.under_feet_px,
                .near_feet_px = pst.near_feet_px,
                .ahead_px = pst.ahead_px,
                .total_px = pst.total_px,
                .in_no_go_zone = pst.in_no_go_zone,
            };
        };

        auto init_cap = ctx.frames->capture();
        if (!init_cap.ok() || init_cap.value.empty()) {
            detail::emit_warn(ctx, "大码头脱困初检抓帧失败，放弃本次脱困尝试");
            return coastal::LargeDockEscapeStatus::Failed;
        }
        const CoastalSceneSegment init_sc = segment_coastal_scene(
            init_cap.value.view(), seg_ai, ctx.mapper, cfg.use_onnx,
            resolve_patrol_beach_seg(ctx, seg_ai, cfg.use_onnx), false);
        const PierObstacleState init_pst = analyze_pier_obstacle(init_sc.pier_mask_small.view());
        const coastal::LargeDockScanSample init_sample = make_sample(init_sc, init_pst);

        const bool pier_mask_trapped =
            coastal::is_trapped_on_large_dock(init_sample) ||
            (init_pst.under_feet_px >= 1200 || init_pst.near_feet_px >= 2500 || init_pst.total_px >= 8000);
        const bool maybe_surrounded_by_sea =
            (init_sc.ocean.ocean_ratio >= 0.04 || init_sc.raw_deep_ocean_ratio >= 0.04 ||
             init_sc.inland_grass_ratio < 0.18);
        if (require_dock_confirm && !(pier_mask_trapped || maybe_surrounded_by_sea)) {
            return coastal::LargeDockEscapeStatus::Failed;
        }
        if (startup_land_veto &&
            startup_onnx_coast_conflicts_with_land(init_cap.value.view(), init_sc, ctx.mapper)) {
            return coastal::LargeDockEscapeStatus::Failed;
        }

        const double local_dock_budget_s =
            cfg.enable_visit_unstuck ? std::min(18.0, coastal::kLargeDockEscapeBudgetS) : coastal::kLargeDockEscapeBudgetS;
        const double escape_deadline = std::min(deadline, ctx.clock->now_s() + local_dock_budget_s);
        stick.release_camera(TouchReleaseReason::SharpTurn);
        stick.release_move(TouchReleaseReason::SharpTurn);

        const double pitch_up_seg = coastal::kLargeDockPitchUpDyPx * 0.5;
        int pitch_up_drags = 0;
        auto restore_pitch = [&]() {
            if (pitch_up_drags <= 0) {
                return;
            }
            const int drags_to_restore = pitch_up_drags;
            pitch_up_drags = 0;
            const double pitch_down_seg = coastal::kLargeDockPitchDownDyPx * 0.5;
            bool ok = true;
            for (int p = 0; p < drags_to_restore && ok; ++p) {
                ok = stick.drag_camera(0.0, pitch_down_seg, 4, 0.015, false);
            }
            if (!ok) {
                detail::emit_warn(ctx, "大码头脱困恢复视角俯仰失败");
            }
            ctx.clock->sleep_s(0.12);
        };
        struct PitchRestoreGuard {
            decltype(restore_pitch)& fn;
            ~PitchRestoreGuard() { fn(); }
        } pitch_guard{restore_pitch};

        // 开局 lock_top_down_pitch 会将俯仰压至机械顶死极限（+960px~+1080px），
        // 仅抬 2×-120px=-240px 在 60k 宽甲板内部仍只见木板与顶棚；直接抬满 4×-120px=-480px 看清三面海地平线，
        // 离开阶段 A 时由 pitch_guard 精确下压等量还原。
        constexpr int kStageAPitchUpSteps = 4;
        bool pitch_up_ok = true;
        for (int p = 0; p < kStageAPitchUpSteps && pitch_up_ok; ++p) {
            pitch_up_ok = stick.drag_camera(0.0, pitch_up_seg, 4, 0.015, false);
            if (pitch_up_ok) {
                ++pitch_up_drags;
            }
        }
        if (!pitch_up_ok) {
            detail::emit_warn(ctx, "大码头脱困抬高俯视视角失败，中止本次环扫");
            prev_frame = {};
            return coastal::LargeDockEscapeStatus::Failed;
        }
        ctx.clock->sleep_s(0.14);

        const double eff_dpp = stick.effective_deg_per_camera_px720(nav.calibrated_deg_per_camera_px());
        const int scan_steps = coastal::compute_large_dock_scan_steps(eff_dpp);
        std::vector<coastal::LargeDockScanSample> scan_samples;
        scan_samples.reserve(static_cast<std::size_t>(scan_steps));
        bool scan_drag_failed = false;
        int steps_dragged = 0;
        for (int k = 0; k < scan_steps && !ctx.should_stop() && ctx.clock->now_s() < escape_deadline; ++k) {
            if (auto sc_cap = ctx.frames->capture(); sc_cap.ok() && !sc_cap.value.empty()) {
                const CoastalSceneSegment sc_k = segment_coastal_scene(
                    sc_cap.value.view(), seg_ai, ctx.mapper, cfg.use_onnx,
                    resolve_patrol_beach_seg(ctx, seg_ai, cfg.use_onnx), false);
                const PierObstacleState pst_k = analyze_pier_obstacle(sc_k.pier_mask_small.view());
                scan_samples.push_back(make_sample(sc_k, pst_k));
            } else {
                detail::emit_warn(ctx, "大码头环扫第 " + std::to_string(k) + " 步抓帧失败，剔除该无效样本");
                scan_samples.push_back(coastal::LargeDockScanSample{.valid = false});
            }
            if (k + 1 < scan_steps) {
                if (stick.drag_camera(coastal::kLargeDockScanStepDxPx, 0.0, 4, 0.015, false)) {
                    nav::record_cam_drag_yaw(nav, coastal::kLargeDockScanStepDxPx);
                    ++steps_dragged;
                } else {
                    scan_drag_failed = true;
                    break;
                }
                ctx.clock->sleep_s(0.10);
            }
        }

        if (ctx.should_stop() || ctx.clock->now_s() >= escape_deadline) {
            restore_pitch();
            return coastal::LargeDockEscapeStatus::Stopped;
        }
        const coastal::LargeDockHeadingChoice heading = coastal::select_large_dock_exit_heading(scan_samples);
        const bool confirmed_dock =
            pier_mask_trapped || (heading.valid && heading.max_ocean >= 0.06 && heading.min_ocean <= 0.04);
        if (scan_drag_failed || !heading.valid || (require_dock_confirm && !confirmed_dock)) {
            restore_pitch();
            prev_frame = {};
            return coastal::LargeDockEscapeStatus::Failed;
        }

        const int target_idx = heading.best_index;
        const auto& best_sample = scan_samples[static_cast<std::size_t>(target_idx)];
        detail::emit_info(ctx, "检测到身处大码头/木甲板（脚下 " +
                                   std::to_string(std::max(init_pst.under_feet_px, init_pst.near_feet_px) / 1000) +
                                   "k，环扫" + std::to_string(scan_samples.size()) + "步全周海面 " +
                                   std::to_string(static_cast<int>(heading.min_ocean * 100.0)) + "%~" +
                                   std::to_string(static_cast<int>(heading.max_ocean * 100.0)) +
                                   "%），锁定陆侧出口方向 k=" + std::to_string(target_idx) +
                                   "(草=" + std::to_string(static_cast<int>(best_sample.inland_grass_ratio * 100.0)) +
                                   "%,雪=" + std::to_string(static_cast<int>(best_sample.inland_snow_ratio * 100.0)) +
                                   "%,海=" + std::to_string(static_cast<int>(best_sample.ocean_ratio * 100.0)) +
                                   "%) 自动脱困……");

        // 始终沿环扫反方向精确原路回退至 target_idx（<= 0 步），彻底消除 360° 灵敏度误差导致向前跨圈落入 47% 海面的偏差。
        const int rewind_dk = coastal::compute_exact_scan_rewind_steps(target_idx, steps_dragged);
        const int steps_turn = std::abs(rewind_dk);
        const double dir_dx = (rewind_dk >= 0) ? coastal::kLargeDockScanStepDxPx : -coastal::kLargeDockScanStepDxPx;
        const double best_land_ratio = std::max(best_sample.inland_grass_ratio, best_sample.inland_snow_ratio);
        const bool use_peak_rewind_lock = (best_land_ratio >= coastal::kLargeDockRewindLockMinGrass);
        const double peak_lock_grass = std::max(
            coastal::kLargeDockRewindLockMinGrass,
            best_land_ratio * coastal::kLargeDockRewindPeakRatio);
        for (int s = 0; s < steps_turn && !ctx.should_stop() && ctx.clock->now_s() < escape_deadline; ++s) {
            if (stick.drag_camera(dir_dx, 0.0, 4, 0.015, false)) {
                nav::record_cam_drag_yaw(nav, dir_dx);
            } else {
                detail::emit_warn(ctx, "大码头脱困转向出口航向时镜头拖拽失败");
                break;
            }
            ctx.clock->sleep_s(0.10);
            if (use_peak_rewind_lock) {
                if (auto rw_cap = ctx.frames->capture(); rw_cap.ok() && !rw_cap.value.empty()) {
                    const CoastalSceneSegment rw_sc = segment_coastal_scene(
                        rw_cap.value.view(), seg_ai, ctx.mapper, cfg.use_onnx,
                        resolve_patrol_beach_seg(ctx, seg_ai, cfg.use_onnx), false);
                    const PierObstacleState rw_pst = analyze_pier_obstacle(rw_sc.pier_mask_small.view());
                    if (coastal::is_direct_large_dock_exit(make_sample(rw_sc, rw_pst), peak_lock_grass)) {
                        PETIT_DBG_LOG(ctx, "[PATROL_EVT] large_dock_rewind_peak_lock step=" +
                                               std::to_string(s + 1) + "/" + std::to_string(steps_turn) +
                                               " grass=" + std::to_string(static_cast<int>(rw_sc.inland_grass_ratio * 100.0)));
                        break;
                    }
                }
            }
        }
        restore_pitch();

        // 阶段 B：关闭遇海与遇木板早停，沿背海朝陆方向连续推进，顶栏杆/货箱时自适应滑墙绕行。
        const double fwd_ang = -VirtualJoystick::kPi * 0.5;
        bool off_deck_confirmed = false;
        int consecutive_stalls = 0;
        int same_side_dodges = 0;
        int wall_flips = 0;
        int stagnant_segs = 0;
        int dodge_sign = (fallback_side == OceanSide::Left) ? 1 : -1;
        coastal::LargeDockScanSample last_chk = init_sample;
        int prev_under_px = init_sample.under_feet_px;
        int prev_near_px = init_sample.near_feet_px;
        constexpr int kFullDeckUnderPx = 34000;
        constexpr int kFullDeckNearPx = 55000;
        constexpr int kStagnantDeltaUnderPx = 1500;
        constexpr int kStagnantDeltaNearPx = 3000;

        for (int seg = 0; seg < coastal::kLargeDockMaxWalkSegments && !ctx.should_stop() && ctx.clock->now_s() < escape_deadline; ++seg) {
            const auto st = walk_coastal_guarded(
                ctx, stick, nav, fwd_ang, coastal::kLargeDockWalkSegmentS, fallback_side, coast_track_offset,
                /*stop_on_ocean=*/false, /*stop_on_front_ocean=*/false,
                /*stop_on_shore_lane=*/false, /*stop_if_ocean_lost=*/false,
                0.0, 0.18, 4, nullptr, /*stop_on_pier=*/false, seg_ai, false, 0.95);
            if (st == GuardWalkStatus::Stopped) {
                return coastal::LargeDockEscapeStatus::Stopped;
            }

            bool wood_plateau_stagnant = false;
            bool chk_cap_ok = false;
            if (auto chk_cap = ctx.frames->capture(); chk_cap.ok() && !chk_cap.value.empty()) {
                chk_cap_ok = true;
                const CoastalSceneSegment chk_sc = segment_coastal_scene(
                    chk_cap.value.view(), seg_ai, ctx.mapper, cfg.use_onnx,
                    resolve_patrol_beach_seg(ctx, seg_ai, cfg.use_onnx), false);
                const PierObstacleState chk_pst = analyze_pier_obstacle(chk_sc.pier_mask_small.view());
                last_chk = make_sample(chk_sc, chk_pst);
                const bool flat_wood =
                    (last_chk.under_feet_px >= kFullDeckUnderPx && last_chk.near_feet_px >= kFullDeckNearPx) ||
                    (std::abs(last_chk.under_feet_px - prev_under_px) < kStagnantDeltaUnderPx &&
                     std::abs(last_chk.near_feet_px - prev_near_px) < kStagnantDeltaNearPx &&
                     last_chk.under_feet_px >= coastal::kLargeDockEnterUnderFeetPx);
                stagnant_segs = flat_wood ? (stagnant_segs + 1) : 0;
                prev_under_px = last_chk.under_feet_px;
                prev_near_px = last_chk.near_feet_px;
                wood_plateau_stagnant = (stagnant_segs >= 2);
                PETIT_DBG_LOG(ctx, "[PATROL_EVT] large_dock_step seg=" + std::to_string(seg + 1) +
                                       " under_px=" + std::to_string(last_chk.under_feet_px) +
                                       " near_px=" + std::to_string(last_chk.near_feet_px) +
                                       " oc=" + std::to_string(static_cast<int>(last_chk.ocean_ratio * 100.0)) +
                                       " grass=" + std::to_string(static_cast<int>(last_chk.inland_grass_ratio * 100.0)) +
                                       " stalled=" + std::to_string(st == GuardWalkStatus::Stalled ? 1 : 0) +
                                       " stag=" + std::to_string(stagnant_segs));
                if (coastal::is_clear_of_large_dock(last_chk)) {
                    off_deck_confirmed = true;
                    break;
                }
                const double eff_oc = std::max(last_chk.ocean_ratio, last_chk.raw_deep_ocean_ratio);
                // 仅当未直面大片深海护栏（eff_oc < 0.42）且脚下木板显著下降时，才视作接近陆地坡道口；
                // 若直面海护栏（eff_oc >= 0.42，例如 oc=69%~72% 且 near_px=0），绝不可屏蔽避海转镜！
                const bool near_exit_threshold =
                    ((last_chk.under_feet_px < coastal::kLargeDockEnterUnderFeetPx) ||
                     (last_chk.near_feet_px < 12000)) &&
                    (eff_oc < 0.42);
                const double turn_away_oc_thresh =
                    (seg == 0) ? coastal::kLargeDockHeadingGuardMinOcean : coastal::kLargeDockSeaTurnAwayMinOcean;
                bool turned_away_from_sea = false;
                if (!near_exit_threshold && eff_oc >= turn_away_oc_thresh) {
                    // 三面环海码头严禁盲目 180° 掉头（否则在东西两侧海护栏间乒乓往返）；
                    // 改为按 90° 步进（每次 2×210px=420px，最多 3 次覆盖全部四向），见无海面方向即停锁。
                    // 注意：若脚下/近脚木板已显著下降（已走到坡道口即将踏上沙滩），海面出现说明已到海滩边，绝不可转回码头！
                    turned_away_from_sea = true;
                    const double qtr_step_dx = ((dodge_sign > 0) ? coastal::kLargeDockSeaQuarterTurnDxPx
                                                                 : -coastal::kLargeDockSeaQuarterTurnDxPx) * 0.5;
                    for (int qtr = 0; qtr < 3 && !ctx.should_stop() && ctx.clock->now_s() < escape_deadline; ++qtr) {
                        bool qtr_drag_ok = true;
                        for (int s2 = 0; s2 < 2 && !ctx.should_stop(); ++s2) {
                            if (stick.drag_camera(qtr_step_dx, 0.0, 4, 0.015, false)) {
                                nav::record_cam_drag_yaw(nav, qtr_step_dx);
                            } else {
                                qtr_drag_ok = false;
                                detail::emit_warn(ctx, "大码头脱困避海 90° 转镜失败");
                                break;
                            }
                            ctx.clock->sleep_s(0.06);
                        }
                        if (!qtr_drag_ok) {
                            break;
                        }
                        if (auto q_cap = ctx.frames->capture(); q_cap.ok() && !q_cap.value.empty()) {
                            const CoastalSceneSegment q_sc = segment_coastal_scene(
                                q_cap.value.view(), seg_ai, ctx.mapper, cfg.use_onnx,
                                resolve_patrol_beach_seg(ctx, seg_ai, cfg.use_onnx), false);
                            const double q_oc = std::max(q_sc.ocean.ocean_ratio, q_sc.raw_deep_ocean_ratio);
                            if (q_oc < coastal::kLargeDockHeadingGuardMinOcean) {
                                PETIT_DBG_LOG(ctx, "[PATROL_EVT] large_dock_sea_clear qtr=" + std::to_string(qtr + 1) +
                                                       " oc=" + std::to_string(static_cast<int>(q_oc * 100.0)));
                                break;
                            }
                        }
                    }
                }
                if (turned_away_from_sea) {
                    // 刚把镜头转离海侧栏杆，下一拍直接沿新无海方向前进，不再对旧方向做无效侧滑。
                    stagnant_segs = 0;
                    continue;
                }
            } else {
                detail::emit_warn(ctx, "大码头推进第 " + std::to_string(seg + 1) + " 段抓帧失败，保持当前状态继续探测");
            }

            const bool effectively_stalled = (st == GuardWalkStatus::Stalled) || wood_plateau_stagnant;
            if (effectively_stalled && !ctx.should_stop() && ctx.clock->now_s() < escape_deadline) {
                ++consecutive_stalls;
                stagnant_segs = 0;
                // 先纯后退脱离护栏/木柱 V 形死角，避免侧滑仍贴死碰撞盒导致双侧连卡。
                const double back_ang = fwd_ang + VirtualJoystick::kPi;
                const auto back_st = walk_coastal_guarded(
                    ctx, stick, nav, back_ang, coastal::kLargeDockCornerBackoffS, fallback_side, coast_track_offset,
                    /*stop_on_ocean=*/false, /*stop_on_front_ocean=*/false,
                    /*stop_on_shore_lane=*/false, /*stop_if_ocean_lost=*/false,
                    0.0, 0.12, 3, nullptr, /*stop_on_pier=*/false, seg_ai, false, 0.90);
                if (back_st == GuardWalkStatus::Stopped) {
                    return coastal::LargeDockEscapeStatus::Stopped;
                }
                if (!stick.tap_slot("jump_button", 0.04, false)) {
                    PETIT_DBG_LOG(ctx, "[PATROL_EVT] large_dock_jump_tap_failed");
                }
                const double stall_eff_oc = std::max(last_chk.ocean_ratio, last_chk.raw_deep_ocean_ratio);
                const double stall_eff_land = std::max(last_chk.inland_grass_ratio, last_chk.inland_snow_ratio);
                const bool facing_clear_land_sector =
                    (stall_eff_land >= coastal::kLargeDockDirectExitMinGrass &&
                     stall_eff_oc < coastal::kLargeDockLandLockMaxOcean);
                constexpr int kDescendingRampNearPx = 48000;
                const bool still_on_full_deck =
                    (last_chk.under_feet_px >= kFullDeckUnderPx &&
                     last_chk.near_feet_px >= kDescendingRampNearPx);
                const bool allow_plateau_turn90 =
                    consecutive_stalls >= 3 &&
                    still_on_full_deck &&
                    (!facing_clear_land_sector || wall_flips >= 1) &&
                    coastal::should_rotate_camera_on_large_dock_stall(last_chk, consecutive_stalls);
                if (allow_plateau_turn90) {
                    // 连续 3 拍仍在满甲板停滞（未开始下斜坡 near_px >= 48k），且非首次面对陆侧草地（或已翻转仍撞栏杆死角），
                    // 旋转 90° 切换新轴线；正在下出口斜坡（near_px < 48k）时严禁 90° 转回甲板！
                    const double qtr_step_dx = ((dodge_sign > 0) ? coastal::kLargeDockSeaQuarterTurnDxPx
                                                                 : -coastal::kLargeDockSeaQuarterTurnDxPx) * 0.5;
                    bool turn_ok = true;
                    for (int s2 = 0; s2 < 2 && !ctx.should_stop(); ++s2) {
                        if (stick.drag_camera(qtr_step_dx, 0.0, 4, 0.015, false)) {
                            nav::record_cam_drag_yaw(nav, qtr_step_dx);
                        } else {
                            turn_ok = false;
                            detail::emit_warn(ctx, "大码头满甲板停滞 90° 换向转镜失败");
                            break;
                        }
                        ctx.clock->sleep_s(0.06);
                    }
                    if (turn_ok) {
                        PETIT_DBG_LOG(ctx, "[PATROL_EVT] large_dock_plateau_turn90 sign=" + std::to_string(dodge_sign));
                        consecutive_stalls = 0;
                        same_side_dodges = 0;
                        wall_flips = 0;
                        continue;
                    }
                }
                // Bug-2 沿栏杆单侧持续横移滑墙（保持镜头锁定陆侧轴线不转偏）：
                // 使用 0.18s×4 拍（0.72s）确认真撞死角；绝不在同拍反滑抵消位移。
                const double dodge_ang =
                    coastal::compute_large_dock_stall_dodge_angle(fwd_ang, consecutive_stalls, dodge_sign);
                const double dodge_dur =
                    coastal::kLargeDockDodgeSegmentS + ((consecutive_stalls >= 2) ? 0.40 : 0.0);
                const auto dodge_st = walk_coastal_guarded(
                    ctx, stick, nav, dodge_ang, dodge_dur, fallback_side, coast_track_offset,
                    /*stop_on_ocean=*/false, /*stop_on_front_ocean=*/false,
                    /*stop_on_shore_lane=*/false, /*stop_if_ocean_lost=*/false,
                    0.0, 0.18, 4, nullptr, /*stop_on_pier=*/false, seg_ai, false, 0.90);
                if (dodge_st == GuardWalkStatus::Stopped) {
                    return coastal::LargeDockEscapeStatus::Stopped;
                }
                ++same_side_dodges;
                if (dodge_st == GuardWalkStatus::Stalled || same_side_dodges >= 3) {
                    dodge_sign = -dodge_sign;
                    same_side_dodges = 0;
                    ++wall_flips;
                    PETIT_DBG_LOG(ctx, "[PATROL_EVT] large_dock_wall_flip sign=" + std::to_string(dodge_sign) +
                                           " corner_hit=" + std::to_string(dodge_st == GuardWalkStatus::Stalled ? 1 : 0));
                    if (cfg.enable_visit_unstuck && wall_flips >= 1) {
                        detail::emit_info(ctx, "大码头滑墙首次换向仍受阻，提前交由回本岛固定出港脱困……");
                        break;
                    }
                }
            } else if (chk_cap_ok && last_chk.under_feet_px < coastal::kLargeDockEnterUnderFeetPx) {
                // 仅当新鲜抓帧确认脚下木板像素显著下降（确已走上出口坡道）时才清零累计停滞计数。
                consecutive_stalls = 0;
                same_side_dodges = 0;
                wall_flips = 0;
            }
        }

        if (ctx.should_stop()) {
            return coastal::LargeDockEscapeStatus::Stopped;
        }
        if (!off_deck_confirmed) {
            detail::emit_warn(ctx, "大码头自动脱困未能在预算内完全离开木甲板（脚下仍剩 " +
                                       std::to_string(std::max(last_chk.under_feet_px, last_chk.near_feet_px) / 1000) +
                                       "k），严禁误报成功");
            prev_frame = {};
            return coastal::LargeDockEscapeStatus::Failed;
        }

        // 阶段 C（R50 提速）：确认脚下已离板后直接以略抬俯仰（raised=true）执行限时 9.5s 扫海重锁海岸，
        // 跳过原先无上限 raised=false + raised=true 两次完整 360° 慢扫（30s+）；若广场/建筑遮挡则带码头保护侧移后限时 8.5s 补扫。
        OceanSide probe_side = fallback_side;
        bool locked = scan_360_in_place(ctx, stick, nav, deadline, /*raised=*/true, probe_side,
                                        coast_track_offset, seg_ai, /*require_turn=*/false,
                                        /*deep_confirm_min=*/0.030, nullptr, /*max_sweep_s=*/9.5,
                                        /*force_scan_sign=*/0.0, startup_land_veto);
        if (!locked && !ctx.should_stop() && ctx.clock->now_s() < deadline) {
            const int max_slide_tries = cfg.enable_visit_unstuck ? 1 : 2;
            for (int slide_try = 0;
                 slide_try < max_slide_tries && !locked && !ctx.should_stop() && ctx.clock->now_s() < deadline;
                 ++slide_try) {
                const int cur_sign = (slide_try == 0) ? dodge_sign : -dodge_sign;
                const double slide_ang = fwd_ang + ((cur_sign > 0) ? 1.25 : -1.25);
                const double slide_dur =
                    (slide_try == 0) ? coastal::kLargeDockPostEscapeSlideS : (coastal::kLargeDockPostEscapeSlideS + 1.0);
                const auto slide_st = walk_coastal_guarded(
                    ctx, stick, nav, slide_ang, slide_dur, fallback_side, coast_track_offset,
                    /*stop_on_ocean=*/true, /*stop_on_front_ocean=*/true,
                    /*stop_on_shore_lane=*/false, /*stop_if_ocean_lost=*/false,
                    0.05, 0.12, 3, nullptr, /*stop_on_pier=*/true, seg_ai, /*require_deep_ocean_stop=*/true, 0.95);
                if (slide_st == GuardWalkStatus::Stopped) {
                    return coastal::LargeDockEscapeStatus::Stopped;
                }
                locked = scan_360_in_place(ctx, stick, nav, deadline, /*raised=*/true, probe_side,
                                           coast_track_offset, seg_ai, /*require_turn=*/false,
                                           /*deep_confirm_min=*/0.030, nullptr, /*max_sweep_s=*/8.5,
                                           /*force_scan_sign=*/0.0, startup_land_veto);
            }
        }
        if (!locked && !cfg.enable_visit_unstuck && !ctx.should_stop() && ctx.clock->now_s() < deadline) {
            // 离板斜坡直通内陆广场时，海面位于斜后方 ~125°；转角并带码头保护斜向回切开阔沙滩，再扫海重锁。
            constexpr double kStageCReturnStepDxPx = 280.0;
            const double turn_dx = (dodge_sign > 0) ? kStageCReturnStepDxPx : -kStageCReturnStepDxPx;
            for (int s2 = 0; s2 < 2 && !ctx.should_stop(); ++s2) {
                if (stick.drag_camera(turn_dx, 0.0, 4, 0.015, false)) {
                    nav::record_cam_drag_yaw(nav, turn_dx);
                } else {
                    detail::emit_warn(ctx, "大码头离板后斜切归岸转镜失败");
                    break;
                }
                ctx.clock->sleep_s(0.06);
            }
            const auto shore_st = walk_coastal_guarded(
                ctx, stick, nav, fwd_ang, 2.6, fallback_side, coast_track_offset,
                /*stop_on_ocean=*/true, /*stop_on_front_ocean=*/true,
                /*stop_on_shore_lane=*/false, /*stop_if_ocean_lost=*/false,
                0.05, 0.12, 3, nullptr, /*stop_on_pier=*/true, seg_ai, /*require_deep_ocean_stop=*/true, 0.95);
            if (shore_st == GuardWalkStatus::Stopped) {
                return coastal::LargeDockEscapeStatus::Stopped;
            }
            locked = scan_360_in_place(ctx, stick, nav, deadline, /*raised=*/true, probe_side,
                                       coast_track_offset, seg_ai, /*require_turn=*/false,
                                       /*deep_confirm_min=*/0.030, nullptr, /*max_sweep_s=*/8.5,
                                       /*force_scan_sign=*/0.0, startup_land_veto);
        }
        if (ctx.should_stop()) {
            return coastal::LargeDockEscapeStatus::Stopped;
        }
        if (!locked || probe_side == OceanSide::None) {
            detail::emit_warn(ctx, "大码头已离开木甲板，但重锁海岸未见海面");
            prev_frame = {};
            return coastal::LargeDockEscapeStatus::Failed;
        }

        side = probe_side;
        last_known_side = side;
        if (auto post_cap = ctx.frames->capture(); post_cap.ok() && !post_cap.value.empty()) {
            const CoastalSceneSegment post_sc = segment_coastal_scene(
                post_cap.value.view(), seg_ai, ctx.mapper, cfg.use_onnx,
                resolve_patrol_beach_seg(ctx, seg_ai, cfg.use_onnx), false);
            if (post_sc.ocean.ocean_ratio < 0.14 && post_sc.raw_deep_ocean_ratio < 0.10) {
                if (!return_seaward_after_bypass(ctx, stick, nav, side, coast_track_offset, 2.2, seg_ai, 0.0,
                                                 /*stop_on_pier=*/true)) {
                    PETIT_DBG_LOG(ctx, "[PATROL_EVT] large_dock_return_seaward_partial");
                    // R81：刚从大码头向陆侧走下木甲板时，角色正位于码头正后方的干沙滩上，直接向海切回会立刻撞回同一座码头坡道；
                    // 先沿海岸前向平移 2.2s 错开码头横向宽度，再向海切回重锁海岸线，彻底避免误触发 VisitUnstuck！
                    const double clear_dock_ang =
                        -VirtualJoystick::kPi * 0.5 + ((side == OceanSide::Left) ? 0.18 : -0.18);
                    (void)walk_coastal_guarded(ctx, stick, nav, clear_dock_ang, 2.2, side, 50.0,
                                               false, false, false, false, 0.0, 0.10, 3, nullptr,
                                               false, seg_ai, false, 1.0, false, false);
                    if (!ctx.should_stop()) {
                        (void)return_seaward_after_bypass(ctx, stick, nav, side, coast_track_offset, 2.4, seg_ai, 0.0,
                                                          /*stop_on_pier=*/true);
                    }
                    // R51：若横向错开并二次向海切入后仍被大码头栈道阻隔且视野海面极低（oc<8% 且 deep<6%），
                    // 严禁把“背海面桥”的残缺态交回巡海（会立刻 180° 转进干沙滩丢海），再判失败转 VisitUnstuck 固定出港。
                    if (auto re_cap = ctx.frames->capture(); re_cap.ok() && !re_cap.value.empty()) {
                        const CoastalSceneSegment re_sc = segment_coastal_scene(
                            re_cap.value.view(), seg_ai, ctx.mapper, cfg.use_onnx,
                            resolve_patrol_beach_seg(ctx, seg_ai, cfg.use_onnx), false);
                        const PierObstacleState re_pier = analyze_pier_obstacle(re_sc.pier_mask_small.view());
                        if (re_sc.ocean.ocean_ratio < 0.08 && re_sc.raw_deep_ocean_ratio < 0.06 &&
                            (re_pier.ahead_px >= 15000 || re_pier.near_feet_px >= 6000 || re_pier.total_px >= 25000)) {
                            detail::emit_warn(ctx, "大码头离板后仍被栈道阻隔且海面过低（oc=" +
                                                       std::to_string(static_cast<int>(std::lround(re_sc.ocean.ocean_ratio * 100.0))) +
                                                       "%），转交 VisitUnstuck 固定出港");
                            prev_frame = {};
                            return coastal::LargeDockEscapeStatus::Failed;
                        }
                    }
                }
            }
        }

        coast_patrol_use_map_nav = false;
        unknown_side_scan_fails = 0;
        unknown_side_first_lost_t = -1e9;
        lost_coast_streak = 0;
        stall_ticks = 0;
        quick_stall_streak = 0;
        pier_bypass_cooldown_until = ctx.clock->now_s() + coastal::kLargeDockPostEscapeCooldownS;
        pier_cooldown_from_failure = false;
        dock_trap_failures.reset();
        place_history.clear();
        place_warned = false;
        prev_frame = {};
        route_recast.reset();
        coastal_tracker.reset(side);
        if (nav.active()) nav_trk.reset(ctx.clock->now_s());
        detail::emit_info(ctx, std::string("大码头自动脱困成功（已离开木甲板并重锁海岸）：海面在") + side_cn(side) +
                                   "，恢复海岸巡逻");
        return coastal::LargeDockEscapeStatus::Escaped;
    };

    // #468 安全停止前最后一次「后退 1.5s + 俯视/抬头两级 360° 重扫」有界自救：
    // 防止木码头/岩石遮挡把海面切成细条时误判丢海中断整局；每局严格仅 1 次，防死路无限倒退空转。
    auto try_lost_coast_backoff_rescan = [&](bool startup_land_veto = false) -> bool {
        if (lost_coast_stop_retry_used || ctx.should_stop() || (deadline - ctx.clock->now_s()) < 3.0) {
            return false;
        }
        const OceanSide fallback_side = (side != OceanSide::None)
                                            ? side
                                            : ((last_known_side != OceanSide::None) ? last_known_side : OceanSide::Right);

        const auto dock_status = try_escape_large_harbor_dock(startup_land_veto, /*require_dock_confirm=*/true);
        if (dock_status == coastal::LargeDockEscapeStatus::Escaped) {
            lost_coast_stop_retry_used = true;
            return true;
        }
        if (dock_status == coastal::LargeDockEscapeStatus::Stopped) {
            return false;
        }

        detail::emit_info(ctx, "安全停止前先后退 1.5s 并原地重扫海面，排查是否被木码头/岩石遮挡视野……");
        const auto retry = run_lost_coast_stop_retry(
            lost_coast_stop_retry_used,
            [&]() { return ctx.should_stop() || ctx.clock->now_s() >= deadline; },
            [&](double backoff_s) {
                stick.release_camera(TouchReleaseReason::SharpTurn);
                stick.release_move(TouchReleaseReason::SharpTurn);
                const double rem_s = std::max(0.0, deadline - ctx.clock->now_s());
                const double dur_s = std::min(backoff_s, rem_s);
                if (dur_s > 0.05) {
                    (void)walk_coastal_guarded(ctx, stick, nav, VirtualJoystick::kPi * 0.5, dur_s, fallback_side,
                                               coast_track_offset, false, false, false, false, 0.06, 0.12, 3,
                                               nullptr, false, seg_ai);
                }
                return !ctx.should_stop() && ctx.clock->now_s() < deadline;
            },
            [&](bool raised) -> OceanSide {
                OceanSide probe_side = fallback_side;
                const bool locked = scan_360_in_place(ctx, stick, nav, deadline, raised, probe_side,
                                                      coast_track_offset, seg_ai, /*require_turn=*/false,
                                                      /*deep_confirm_min=*/0.040, nullptr, /*max_sweep_s=*/6.0,
                                                      /*force_scan_sign=*/0.0, startup_land_veto);
                return (locked && probe_side != OceanSide::None) ? probe_side : OceanSide::None;
            },
            kLostCoastStopRetryBackoffS);
        if (!retry.recovered || retry.side == OceanSide::None) {
            return false;
        }
        side = retry.side;
        last_known_side = side;
        coast_patrol_use_map_nav = false;
        unknown_side_scan_fails = 0;
        unknown_side_first_lost_t = -1e9;
        lost_coast_streak = 0;
        stall_ticks = 0;
        quick_stall_streak = 0;
        place_history.clear();
        place_warned = false;
        prev_frame = {};
        route_recast.reset();
        coastal_tracker.reset(side);
        stall_grace_until = ctx.clock->now_s() + 2.0;
        if (nav.active()) nav_trk.reset(ctx.clock->now_s());
        detail::emit_info(ctx, std::string("后退 1.5s 重扫成功重新锁定海岸（海面在") + side_cn(side) + "），继续巡逻");
        return true;
    };

    auto try_escape_trapped_on_dock = [&]() -> int {
        // 返回: 0=未触发/未脱困, 1=已脱困应continue, 2=任务停止应break
        if (ctx.should_stop() || ctx.clock->now_s() >= deadline) return 2;
        // 绕行/斜退已改变位置：只用结束后的抓帧，禁止复用入绕时的甲板数据。
        const auto trap_cap = ctx.frames->capture();
        const double observed_s = ctx.clock->now_s();
        std::optional<PierObstacleState> post_failure;
        double trap_grass_ratio = 0.0;
        double trap_snow_ratio = 0.0;
        if (trap_cap.ok() && !trap_cap.value.empty()) {
            const CoastalSceneSegment trap_sc =
                segment_coastal_scene(trap_cap.value.view(), seg_ai, ctx.mapper, cfg.use_onnx,
                                      resolve_patrol_beach_seg(ctx, seg_ai, cfg.use_onnx), false);
            post_failure = analyze_pier_obstacle(trap_sc.pier_mask_small.view());
            trap_grass_ratio = trap_sc.inland_grass_ratio;
            trap_snow_ratio = trap_sc.inland_snow_ratio;
        }
        if (ctx.should_stop() || ctx.clock->now_s() >= deadline) return 2;
        if (!dock_trap_failures.record_failed_bypass(
                post_failure ? &*post_failure : nullptr, observed_s)) return 0;
        const bool trapped_on_large_dock_deck =
            post_failure && (post_failure->under_feet_px >= coastal::kLargeDockEnterUnderFeetPx ||
                             post_failure->near_feet_px >= coastal::kLargeDockEnterNearFeetPx);
        if (trap_grass_ratio >= 0.24 || trap_snow_ratio >= 0.24 || trapped_on_large_dock_deck) {
            const auto v_out =
                try_coastal_visit_reset(trapped_on_large_dock_deck ? "大码头受困回本岛固定出港" : "木码头连续受困脱困",
                                        /*reset_no_catch_after=*/false);
            if (v_out == CoastalVisitResetOutcome::RecoveredToCoast) {
                pier_bypass_cooldown_until = ctx.clock->now_s() + 10.0;
                pier_cooldown_from_failure = false;
                prev_frame = {};
                return 1;
            }
            if (v_out == CoastalVisitResetOutcome::Stopped ||
                v_out == CoastalVisitResetOutcome::GoalReached) {
                return 2;
            }
            if (v_out == CoastalVisitResetOutcome::RecoveryFailed) {
                // 返航未实证时仍可能在好友星球，禁止继续后退扫海、掉头或抛竿。
                res.ok = false;
                session_interrupted = true;
                res.error_code = "VISIT_RECOVERY_FAILED";
                res.interrupt_reason = "visit_recovery_failed";
                res.message = "木码头受困且拜访回家复位未能完成，海岸巡逻安全停止";
                detail::emit_warn(ctx, res.message);
                return 2;
            }
        }
        lost_coast_stop_retry_used = false;
        if (try_lost_coast_backoff_rescan()) {
            pier_bypass_cooldown_until = ctx.clock->now_s() + 10.0;
            pier_cooldown_from_failure = false;
            prev_frame = {};
            return 1;
        }
        return 0;
    };

    auto do_turn_around = [&](bool force_inland_180 = false) -> bool {
        stop_cruise_timing();
        route_recast.reset();
        // 运行期掉头观测点（纯日志发射，受节流窗限频，绝不阻塞或改变掉头控制律）。
        const char* turn_side_tag = (side == OceanSide::Left) ? "left"
                                  : ((side == OceanSide::Right) ? "right" : "none");
        (void)emit_turnaround_shot(ctx, force_inland_180 ? "inland_180" : "coast_turnaround",
                                   turn_side_tag, force_inland_180, &shot_throttle);
        stick.release_camera(TouchReleaseReason::SharpTurn);
        stick.release_move(TouchReleaseReason::SharpTurn);
        nav_trk.flush_yaw();
        const double now = ctx.clock->now_s();
        const OceanSide pre_turn_side = side;
        OceanSide locked = OceanSide::None;
        double sent_yaw_dx = 0.0;
        const int recovery_level = (now - last_turn_t < 14.0) ? ++short_turns : (short_turns = 0);
        const double inland_angle = (side == OceanSide::Left) ? 0.0 : VirtualJoystick::kPi;
        const double back_inland_angle = (side == OceanSide::Left) ? (VirtualJoystick::kPi * 0.25) : (VirtualJoystick::kPi * 0.75);
        // R71：按运行模式与热更新配置统一标定 180° 半圈像素量（MuMu 720p 多指约 800~820px≈180°，避免硬编码 1600px 转成 360°）。
        const double half_turn_px = stick.is_multitouch()
                                        ? std::clamp(pier_tuning.uturn_fallback_yaw_px, 400.0, 2000.0)
                                        : 1600.0;
        const double max_turn_net_px = half_turn_px * 1.26;
        const double full_turn_px = half_turn_px * 2.0;
        const double max_uturn_accept_px = half_turn_px * 1.40;
        const double deg_per_px = 180.0 / std::max(300.0, half_turn_px);
        auto drag_yaw_segmented = [&](double total_dx, int steps = 5, double step_s = 0.012) {
            double rem = total_dx;
            while (std::abs(rem) >= 12.0 && !ctx.should_stop()) {
                const double seg = std::clamp(rem, -215.0, 215.0);
                if (!stick.drag_camera(seg, 0.0, steps, step_s, false)) {
                    break;
                }
                nav::record_cam_drag_yaw(nav, seg);
                sent_yaw_dx += seg;
                rem -= seg;
                if (std::abs(rem) >= 12.0) {
                    ctx.clock->sleep_s(0.03);
                }
            }
        };

        if (recovery_level >= 2) {
            // recovery_level>=2 凹角/巨石死角脱困：斜退 -> 向内陆反侧转足 ~180° -> 视觉验海+星草角对准 -> 仅开阔滩线才短步起步。
            detail::emit_warn(ctx, "连续短距遇阻（礁石/崖壁死角），执行阶梯退让脱困并掉头……");
            // 仅沿来路纯后退 0.50s 离墙，禁止斜向内陆倒退以免退入草地坡道。
            if (!stick.is_multitouch()) {
                (void)walk_coastal_guarded(ctx, stick, nav, VirtualJoystick::kPi * 0.5, 0.50, side, coast_track_offset,
                                           false, false, false, true, 0.08, 0.10, 3, nullptr, false, seg_ai);
            }
            const OceanSide expected_stepped_side =
                (pre_turn_side == OceanSide::Left)
                    ? OceanSide::Right
                    : ((pre_turn_side == OceanSide::Right) ? OceanSide::Left : OceanSide::Right);
            if (!ctx.should_stop()) {
                const double yaw_dx = (side == OceanSide::Left) ? -half_turn_px : half_turn_px;
                drag_yaw_segmented(yaw_dx, 5, 0.012);
            }
            bool front_clear_coast = false;
            if (!ctx.should_stop()) {
                const double kSteppedMaxNetYawPx = max_turn_net_px;
                const double kSteppedMinNetYawPx = half_turn_px * 0.92;
                const double base_turn_sign = (sent_yaw_dx >= 0.0) ? 1.0 : -1.0;
                ctx.clock->sleep_s(0.05);
                for (int align_step = 0; align_step < 3 && !ctx.should_stop(); ++align_step) {
                    auto fc = ctx.frames->capture();
                    if (!fc.ok() || fc.value.empty()) {
                        break;
                    }
                    const ImageView ffv = fc.value.view();
                    const CoastalSceneSegment sc_s =
                        segment_coastal_scene(ffv, seg_ai, ctx.mapper, cfg.use_onnx, resolve_patrol_beach_seg(ctx, seg_ai, cfg.use_onnx), false);
                    Image s_surf;
                    if (sc_s.ocean.ocean_ratio >= 0.02) {
                        s_surf = extend_ocean_with_surf(
                            ffv, sc_s.ocean.mask_small.view(), sc_s.pier_mask_small.view());
                    }
                    const ImageView raw_sm =
                        s_surf.empty() ? sc_s.ocean.mask_small.view() : s_surf.view();
                    const Image sm_hud =
                        petit::coastal::CoastalContourTracker::apply_mobile_hud_mask(raw_sm, ctx.mapper);
                    const ImageView sm_v = sm_hud.view();
                    OceanSide cur_side = detect_ocean_side(sm_v);
                    if (cur_side == OceanSide::None) {
                        cur_side = detect_ocean_side(sc_s.ocean.mask_small.view());
                    }
                    double sum_x = 0.0;
                    double sum_y = 0.0;
                    int oc_cnt = 0;
                    if (!sm_v.empty() && sm_v.width() > 2 && sm_v.height() > 2) {
                        for (int y = 0; y < sm_v.height(); ++y) {
                            const std::uint8_t* r = sm_v.row(y);
                            for (int x = 0; x < sm_v.width(); ++x) {
                                if (r[x] > 127) {
                                    sum_x += static_cast<double>(x);
                                    sum_y += static_cast<double>(y);
                                    ++oc_cnt;
                                }
                            }
                        }
                    }
                    const double ocean_cx_norm =
                        (oc_cnt > 0) ? ((sum_x / static_cast<double>(oc_cnt)) / static_cast<double>(sm_v.width())) : 0.5;
                    const double ocean_cy_norm =
                        (oc_cnt > 0) ? ((sum_y / static_cast<double>(oc_cnt)) / static_cast<double>(sm_v.height())) : 1.0;
                    const double cur_oc = std::max(sc_s.ocean.ocean_ratio, sc_s.raw_deep_ocean_ratio);
                    const auto ca_s = analyze_coastline(sm_v, expected_stepped_side, coast_track_offset);
                    const double front_star_grass = detail::detect_front_star_grass_ratio(
                        ffv, sm_v, sc_s.pier_mask_small.view(), sc_s.tidal_mask_small.view());
                    const double eff_grass = std::max(sc_s.inland_grass_ratio, front_star_grass);
                    const Close3DBoulderHit b3d_s =
                        detect_close_3d_boulder_block(ffv, sm_v, sc_s.pier_mask_small.view());

                    const bool ocean_on_expected =
                        (cur_side == expected_stepped_side) && (cur_oc >= 0.06) && (ocean_cy_norm <= 0.68);
                    const bool ocean_too_bottom_or_centered =
                        (ocean_cy_norm > 0.68) ||
                        (expected_stepped_side == OceanSide::Left && ocean_cx_norm >= 0.38) ||
                        (expected_stepped_side == OceanSide::Right && ocean_cx_norm <= 0.62);
                    const bool star_grass_ahead = (eff_grass >= 0.14);
                    front_clear_coast =
                        ocean_on_expected && !ocean_too_bottom_or_centered && !star_grass_ahead &&
                        !b3d_s.detected && ca_s.has_ahead_coast && (ca_s.ahead_corridor_water_ratio < 0.24) &&
                        (!ca_s.steer_err_x_720.has_value() || std::abs(*ca_s.steer_err_x_720) <= 135.0);
                    if (front_clear_coast) {
                        locked = expected_stepped_side;
                        break;
                    }
                    double adj_dx = 0.0;
                    if (!ocean_on_expected || ocean_too_bottom_or_centered || star_grass_ahead ||
                        b3d_s.detected || !ca_s.has_ahead_coast) {
                        // 海面落在底侧/未翻至预期新侧，或前方紧贴黄星草窄角/巨石：沿原半圈转向微幅补转摆正滩线。
                        adj_dx = base_turn_sign * 180.0;
                    } else if (ca_s.steer_err_x_720.has_value() && std::abs(*ca_s.steer_err_x_720) > 135.0) {
                        adj_dx = std::clamp((*ca_s.steer_err_x_720) * 0.75, -180.0, 180.0);
                    } else {
                        break;
                    }
                    // 严格保底 >=1480px（防反向倒扣清零）并硬封顶总净偏航 <=2020px (<=226°)。
                    double projected = sent_yaw_dx + adj_dx;
                    if ((sent_yaw_dx * adj_dx) < 0.0 && std::abs(projected) < kSteppedMinNetYawPx) {
                        const double max_trim = std::max(0.0, std::abs(sent_yaw_dx) - kSteppedMinNetYawPx);
                        adj_dx = std::copysign(std::min(std::abs(adj_dx), max_trim), adj_dx);
                        projected = sent_yaw_dx + adj_dx;
                    }
                    if (std::abs(projected) > kSteppedMaxNetYawPx &&
                        std::abs(projected) > std::abs(sent_yaw_dx)) {
                        adj_dx = std::copysign(kSteppedMaxNetYawPx, projected) - sent_yaw_dx;
                    }
                    if (std::abs(adj_dx) < 20.0) {
                        break;
                    }
                    if (!stick.drag_camera(adj_dx, 0.0, 5, 0.014, false)) {
                        break;
                    }
                    nav::record_cam_drag_yaw(nav, adj_dx);
                    sent_yaw_dx += adj_dx;
                    ctx.clock->sleep_s(0.045);
                }
            }
            // 严禁在海面未摆回期望侧或前方紧贴星草窄角时盲走 0.90s；仅开阔滩线已对准后短步带地形守卫起步。
            if (front_clear_coast && !ctx.should_stop()) {
                (void)walk_coastal_guarded(ctx, stick, nav, -VirtualJoystick::kPi * 0.5, 0.45,
                                           expected_stepped_side, coast_track_offset,
                                           false, true, false, true, 0.06, 0.12, 3, nullptr, false, seg_ai,
                                           /*require_deep_ocean_stop=*/false, /*move_mag=*/1.0,
                                           /*stop_on_inland_terrain=*/true);
            }
            short_turns = 0;
        } else if (side == OceanSide::None) {
            // 方向未知时按推测侧的反面转足 half_turn_px (≈180°)；完全没有历史则按右侧反面走。
            const OceanSide guess_side =
                (pre_turn_side != OceanSide::None) ? pre_turn_side : OceanSide::Right;
            detail::emit_info(ctx, std::string("侧别未知（") + side_cn(pre_turn_side) +
                                       "），按推测侧 " + side_cn(guess_side) + " 的反方向掉头……");
            // 仅单指桌面模式倒退，多指模式直接原地转视角 180° 避免倒退跑进草地。
            if (!stick.is_multitouch()) {
                (void)walk_coastal_guarded(ctx, stick, nav, VirtualJoystick::kPi * 0.5, 0.95, guess_side,
                                           coast_track_offset, false, false, false, false, 0.06, 0.12, 3, nullptr,
                                           false, seg_ai);
            }
            if (!ctx.should_stop()) {
                const double yaw_dx = (guess_side == OceanSide::Left) ? -half_turn_px : half_turn_px;
                drag_yaw_segmented(yaw_dx, 5, 0.012);
            }
            short_turns = 0;
        } else if (side != OceanSide::None) {
            // R69：多指模式掉头严禁先倒退乱跑进草地！直接松开摇杆原地转视角 180°；
            // 单指桌面模式保留原倒退脱困。
            stick.release_move(TouchReleaseReason::SharpTurn);
            stick.release_camera(TouchReleaseReason::SharpTurn);
            if (!stick.is_multitouch()) {
                const double back_s = (recovery_level == 0) ? 0.80 : 0.95;
                (void)walk_coastal_guarded(ctx, stick, nav, VirtualJoystick::kPi * 0.5, back_s, side,
                                           coast_track_offset, false, false, false, false, 0.05, 0.10, 3, nullptr,
                                           false, seg_ai);
            }
            if (!ctx.should_stop() && !stick.is_multitouch()) {
                if (recovery_level == 0) {
                    (void)walk_coastal_guarded(ctx, stick, nav, inland_angle, 0.18, side, coast_track_offset,
                                               false, false, false, true, 0.12, 0.10, 3, nullptr, false, seg_ai);
                } else {
                    (void)walk_coastal_guarded(ctx, stick, nav, back_inland_angle, 0.36, side, coast_track_offset,
                                               false, false, false, true, 0.10, 0.10, 3, nullptr, false, seg_ai);
                }
            }

            // R35/R69：真掉头前锁定方向信息（pre_turn_side -> expected_post_side），
            // 多指模式使用热更新 uturn_min_turn_px 并在下方用独立 drag_camera 转满 180°（杜绝 slew_camera 撞边界卡在 181px）。
            const int min_turn_cfg_px = stick.is_multitouch()
                                            ? static_cast<int>(std::lround(pier_tuning.uturn_min_turn_px))
                                            : 1200;
            SmoothTurnConfig tcfg{};
            tcfg.ramp_end_dx = 220;
            tcfg.ramp_min_dx = 110;
            tcfg.ramp_max_dx = 150;
            tcfg.cruise_end_dx = std::max(520, min_turn_cfg_px);
            tcfg.cruise_dx = 180;
            tcfg.late_search_dx = 120;
            tcfg.converge_start_dx = std::max(480, min_turn_cfg_px - 60);
            tcfg.min_turn_dx = min_turn_cfg_px;
            tcfg.max_total_dx = static_cast<int>(std::lround(half_turn_px * 1.25));
            tcfg.fine_min_dx = 45;
            tcfg.fine_max_dx = 95;
            tcfg.fine_kp = 0.48;
            tcfg.max_duration_s = 4.5;
            tcfg.max_ahead_water = 0.28;
            // 前方已执行守卫倒退，close_to_rock=false 避免重复二次盲退。
            SmoothTurnServo servo(side, tcfg, /*close_to_rock=*/false);
            int consecutive_drag_fails = 0;
            for (int iter = 0; iter < 28 && !ctx.should_stop(); ++iter) {
                // 09-H: 包括首轮 iter==0 在内每轮先采新鲜帧，采帧失败/空帧直接退出，禁止以空观测盲驱伺服。
                auto c = ctx.frames->capture();
                if (!c.ok() || c.value.empty()) {
                    break;
                }
                const ImageView cfv = c.value.view();
                const CoastalSceneSegment sc_t = segment_coastal_scene(cfv, seg_ai, ctx.mapper, cfg.use_onnx, resolve_patrol_beach_seg(ctx, seg_ai, cfg.use_onnx), false);
                const OceanSegmentResult& oc = sc_t.ocean;
                const Image surf_oc = (oc.ocean_ratio >= 0.02)
                    ? extend_ocean_with_surf(cfv, oc.mask_small.view(), sc_t.pier_mask_small.view())
                    : Image{};
                const ImageView turn_mask = surf_oc.empty() ? oc.mask_small.view() : surf_oc.view();
                const OceanSide obs_side = detect_ocean_side(turn_mask);
                const auto ca = analyze_coastline(turn_mask, servo.target_side(), coast_track_offset);
                const double oc_ratio = ca.ocean_ratio;
                // 计算目标内陆半区海面占比，>=0.18 时禁止提前假锁，确保转足 180°。
                double inland_ocean_ratio = 0.0;
                if (!turn_mask.empty() && turn_mask.width() > 4 && turn_mask.height() > 4) {
                    const int tw = turn_mask.width();
                    const int th = turn_mask.height();
                    const int y0 = th / 5;
                    const int y1 = (th * 4) / 5;
                    const int x0 = (servo.target_side() == OceanSide::Left) ? (tw / 2) : 0;
                    const int x1 = (servo.target_side() == OceanSide::Left) ? tw : (tw / 2);
                    int hits = 0;
                    int tot = 0;
                    for (int yy = y0; yy < y1; ++yy) {
                        const std::uint8_t* r = turn_mask.ptr(0, yy);
                        for (int xx = x0; xx < x1; ++xx) {
                            ++tot;
                            if (r[xx] > 127) ++hits;
                        }
                    }
                    if (tot > 0) inland_ocean_ratio = static_cast<double>(hits) / static_cast<double>(tot);
                }
                const bool has_ahead = ca.has_ahead_coast && (inland_ocean_ratio < 0.18);
                const std::optional<double> steer_err = ca.steer_err_x_720;
                const double ahead_w = ca.ahead_corridor_water_ratio;
                const auto step = servo.step(ctx.clock->now_s(), obs_side, oc_ratio, has_ahead, steer_err, ahead_w);
                if (step.action == SmoothTurnAction::Backoff) {
                    (void)stick.step_move(VirtualJoystick::kPi * 0.5, 1.0, step.backoff_s);
                    if (nav.active()) {
                        nav::record_kinematic_step(nav, VirtualJoystick::kPi * 0.5, 1.0, step.backoff_s);
                    }
                    continue;
                }
                if (step.action == SmoothTurnAction::Yaw || step.action == SmoothTurnAction::Rollback) {
                    if (force_inland_180 && step.action == SmoothTurnAction::Rollback &&
                        std::abs(sent_yaw_dx + static_cast<double>(step.yaw_dx)) < std::abs(sent_yaw_dx)) {
                        // 误入内陆 180° 折返严禁 SmoothTurnAction::Rollback 倒扣已转偏航。
                        break;
                    }
                    if (step.yaw_dx != 0) {
                        // R69：原地 180° 掉头统一使用独立 drag_camera（每次重新落指，绝不撞右滑窗边界卡死在 181px≈20°）。
                        if (stick.drag_camera(static_cast<double>(step.yaw_dx), 0.0, 5, 0.012, false)) {
                            consecutive_drag_fails = 0;
                            sent_yaw_dx += static_cast<double>(step.yaw_dx);
                            if (nav.active()) {
                                nav::record_cam_drag_yaw(nav, static_cast<double>(step.yaw_dx));
                            }
                        } else {
                            // 02-02: 触控失败时立即回撤伺服预提交的偏航记账，严禁凭空推进进角。
                            servo.revert_unapplied_yaw(step.yaw_dx);
                            if (++consecutive_drag_fails >= 2) {
                                break;
                            }
                        }
                    }
                    ctx.clock->sleep_s(0.045);
                    continue;
                }
                if (step.action == SmoothTurnAction::Locked) {
                    locked = step.target_side;
                }
                break;
            }
            if (stick.is_camera_held()) {
                stick.release_camera(TouchReleaseReason::SharpTurn);
            }
            if (locked == OceanSide::None && pre_turn_side != OceanSide::None &&
                std::abs(sent_yaw_dx) >= half_turn_px * 0.90 && !ctx.should_stop()) {
                // R37/R71：已转足 >=90% 半圈，跳过 scan_360_in_place；若超过 108% 则修回 ±half_turn_px。
                if (std::abs(sent_yaw_dx) > half_turn_px * 1.08) {
                    const double target_180 = std::copysign(half_turn_px, sent_yaw_dx);
                    drag_yaw_segmented(target_180 - sent_yaw_dx, 4, 0.012);
                }
                locked = (pre_turn_side == OceanSide::Left) ? OceanSide::Right : OceanSide::Left;
            }
            if (locked == OceanSide::None && !ctx.should_stop() && (deadline - ctx.clock->now_s()) >= 3.5) {
                // 若 SmoothTurnServo 已旋转 >=58% 半圈（>100°），禁止强制 require_turn 再补转把镜头转回 360° 原侧石头；
                // 扫描方向始终与已转偏航同向（绝不反向扫海抵消已完成的 ~180° 偏航）。
                const double kTargetHalfTurnPx = half_turn_px;
                const double kMaxTurnNetYawPx = max_turn_net_px;
                const double kFullTurnPx = full_turn_px;
                const double pre_scan_yaw_dx = sent_yaw_dx;
                const bool need_extra_turn = (std::abs(sent_yaw_dx) < half_turn_px * 0.58);
                const double turn_dir_hint = (pre_turn_side == OceanSide::Left) ? -1.0 : 1.0;
                const double scan_dir_override =
                    (std::abs(sent_yaw_dx) >= 12.0)
                        ? ((sent_yaw_dx > 0.0) ? 1.0 : -1.0)
                        : turn_dir_hint;
                OceanSide scanned_side = (pre_turn_side == OceanSide::Left) ? OceanSide::Right : OceanSide::Left;
                bool via_map_nav = false;
                double scan_net_yaw_dx = 0.0;
                const double inland_scan_sweep_s =
                    (force_inland_180 && std::abs(pre_scan_yaw_dx) >= half_turn_px * 0.90) ? 0.65 : 2.8;
                bool found_coast = scan_360_in_place(ctx, stick, nav, deadline, /*raised=*/true, scanned_side,
                                                     coast_track_offset, seg_ai, /*require_turn=*/need_extra_turn,
                                                     /*deep_confirm_min=*/0.040, &scan_net_yaw_dx,
                                                     /*max_sweep_s=*/inland_scan_sweep_s,
                                                     /*force_scan_sign=*/scan_dir_override);
                if (found_coast) {
                    sent_yaw_dx += scan_net_yaw_dx;
                } else if (force_inland_180 && std::abs(pre_scan_yaw_dx) >= half_turn_px * 0.90 && !ctx.should_stop()) {
                    // 误入内陆已由伺服转足 ~180° 且局部平视扫海未见海时，按最短角归正至精确 ±1600px (≈180°)，
                    // 彻底杜绝失败残余扫视抵消已转偏航并引发后续 0px 回滚清零。
                    const double target_180 = std::copysign(kTargetHalfTurnPx, pre_scan_yaw_dx);
                    double delta_180 = target_180 - (pre_scan_yaw_dx + scan_net_yaw_dx);
                    delta_180 = std::fmod(delta_180, kFullTurnPx);
                    if (delta_180 > kFullTurnPx * 0.5) delta_180 -= kFullTurnPx;
                    if (delta_180 < -kFullTurnPx * 0.5) delta_180 += kFullTurnPx;
                    double rem = delta_180;
                    double applied_delta = 0.0;
                    bool align_drag_ok = true;
                    while (std::abs(rem) >= 12.0 && !ctx.should_stop()) {
                        const double seg = std::clamp(rem, -215.0, 215.0);
                        if (!stick.drag_camera(seg, 0.0, 4, 0.012, false)) {
                            align_drag_ok = false;
                            break;
                        }
                        nav::record_cam_drag_yaw(nav, seg);
                        applied_delta += seg;
                        rem -= seg;
                        ctx.clock->sleep_s(0.03);
                    }
                    sent_yaw_dx = (align_drag_ok && std::abs(rem) < 12.0)
                                      ? target_180
                                      : (pre_scan_yaw_dx + scan_net_yaw_dx + applied_delta);
                } else if (std::abs(scan_net_yaw_dx) >= 12.0) {
                    // 未扫到海时的多圈扫视按整圈折算等效残余偏航，避免多圈累加污染净偏航判定。
                    double wrapped = std::fmod(scan_net_yaw_dx, kFullTurnPx);
                    if (wrapped > kFullTurnPx * 0.5) wrapped -= kFullTurnPx;
                    if (wrapped < -kFullTurnPx * 0.5) wrapped += kFullTurnPx;
                    sent_yaw_dx += wrapped;
                }
                if (!found_coast && run_map_nav_to_coast("掉头后周围未见海面，启用地图寻路返回海边……") == MapCoastNavOutcome::RanArrived) {
                    found_coast = true;
                    via_map_nav = true;
                }
                if (found_coast) {
                    if (!via_map_nav && pre_turn_side != OceanSide::None && scanned_side == pre_turn_side &&
                        !ctx.should_stop()) {
                        // 严格追踪累计净偏航 sent_yaw_dx：
                        // 若已转 >=1200px（接近或超过半圈，如 1980px≈222°），严禁再同向硬补 +1600px 越过 226° 绕回 360°；
                        // 改为按同侧半圈基准 (±1600px≈180°) 做剩余安全额度内微补或反向回调，总净偏航严格封顶 <=2020px(≈226°)。
                        const double turn_dir = (pre_turn_side == OceanSide::Left) ? -1.0 : 1.0;
                        double adjust_dx = 0.0;
                        if (std::abs(sent_yaw_dx) >= half_turn_px * 0.75) {
                            const double target_yaw = std::copysign(kTargetHalfTurnPx, sent_yaw_dx);
                            adjust_dx = target_yaw - sent_yaw_dx;
                            const double projected = sent_yaw_dx + adjust_dx;
                            if (std::abs(projected) > kMaxTurnNetYawPx &&
                                std::abs(projected) > std::abs(sent_yaw_dx)) {
                                adjust_dx = std::copysign(kMaxTurnNetYawPx, projected) - sent_yaw_dx;
                            }
                        } else {
                            const double target_yaw =
                                (std::abs(sent_yaw_dx) >= half_turn_px * 0.25)
                                    ? std::copysign(kTargetHalfTurnPx, sent_yaw_dx)
                                    : (turn_dir * kTargetHalfTurnPx);
                            adjust_dx = std::clamp(target_yaw - sent_yaw_dx, -kTargetHalfTurnPx, kTargetHalfTurnPx);
                            const double projected = sent_yaw_dx + adjust_dx;
                            if (std::abs(projected) > kMaxTurnNetYawPx &&
                                std::abs(projected) > std::abs(sent_yaw_dx)) {
                                adjust_dx = std::copysign(kMaxTurnNetYawPx, projected) - sent_yaw_dx;
                            }
                        }
                        if (std::abs(adjust_dx) >= 12.0) {
                            drag_yaw_segmented(adjust_dx, 5, 0.014);
                            scanned_side = (pre_turn_side == OceanSide::Left) ? OceanSide::Right : OceanSide::Left;
                        } else {
                            scanned_side = (pre_turn_side == OceanSide::Left) ? OceanSide::Right : OceanSide::Left;
                        }
                    }
                    locked = scanned_side;
                }
            }
        }
        // 掉头成功与否只看画面：重新分割一次，海面真的换到另一侧才算过。
        const double kDegPerPx = deg_per_px;
        const double need_px = half_turn_px;
        bool uturn_ok = false;
        if (!ctx.should_stop()) {
            // 水平 180° 掉头不改变俯仰角，省去多余俯视下压动作以提速并保持视角连贯。
            if (auto vc = ctx.frames->capture(); vc.ok()) {
                CoastalSceneSegment vs = segment_coastal_scene(vc.value.view(), seg_ai, ctx.mapper, cfg.use_onnx, resolve_patrol_beach_seg(ctx, seg_ai, cfg.use_onnx), false);
                Image turn_steer_mask;
                if (vs.ocean.ocean_ratio >= 0.03) {
                    turn_steer_mask =
                        extend_ocean_with_surf(vc.value.view(), vs.ocean.mask_small.view(), vs.pier_mask_small.view());
                }
                ImageView turn_mask_view =
                    turn_steer_mask.empty() ? vs.ocean.mask_small.view() : turn_steer_mask.view();
                OceanSide now_side = detect_ocean_side(turn_mask_view);
                const Close3DBoulderHit post_b3d =
                    detect_close_3d_boulder_block(vc.value.view(), turn_mask_view, vs.pier_mask_small.view());
                // 若掉头后正前方仍被另一侧海岸礁石封死，在总偏航硬封顶 <=2020px(≈226°) 额度内补转脱出两石夹角；
                // 严禁反向倒扣已完成近 180° 的净偏航（否则会把 |sent_yaw_dx| 压低到 need_px*0.9 以下误触发 0px 全量回正）。
                if (post_b3d.detected && !ctx.should_stop()) {
                    const double min_half_turn_px = need_px * 0.9;
                    const double esc_mag = std::min(380.0, half_turn_px * 0.25);
                    double esc_dx = (now_side == OceanSide::Left)
                                        ? -esc_mag
                                        : ((now_side == OceanSide::Right)
                                               ? esc_mag
                                               : ((std::abs(sent_yaw_dx) >= 12.0)
                                                      ? std::copysign(esc_mag, sent_yaw_dx)
                                                      : ((pre_turn_side == OceanSide::Left) ? -esc_mag : esc_mag)));
                    if (std::abs(sent_yaw_dx) >= min_half_turn_px && (sent_yaw_dx * esc_dx) < 0.0) {
                        if (now_side == OceanSide::None || now_side == pre_turn_side) {
                            esc_dx = std::copysign(esc_mag, sent_yaw_dx);
                        } else {
                            const double max_trim = std::max(0.0, std::abs(sent_yaw_dx) - min_half_turn_px);
                            esc_dx = std::copysign(std::min(std::abs(esc_dx), max_trim), esc_dx);
                        }
                    }
                    const double projected = sent_yaw_dx + esc_dx;
                    if (std::abs(projected) > max_turn_net_px && std::abs(projected) > std::abs(sent_yaw_dx)) {
                        esc_dx = std::copysign(max_turn_net_px, projected) - sent_yaw_dx;
                    }
                    if (std::abs(esc_dx) >= 12.0) {
                        if (stick.drag_camera(esc_dx, 0.0, 5, 0.015, false)) {
                            sent_yaw_dx += esc_dx;
                            nav::record_cam_drag_yaw(nav, esc_dx);
                            // 09-D: 避石补转后必须重采新鲜画面重算掩膜与侧别，严禁复用避石前旧 turn_mask_view 计算修剪量。
                            ctx.clock->sleep_s(0.045);
                            if (!ctx.should_stop()) {
                                if (auto vc_post = ctx.frames->capture(); vc_post.ok() && !vc_post.value.empty()) {
                                    vs = segment_coastal_scene(vc_post.value.view(), seg_ai, ctx.mapper, cfg.use_onnx,
                                                               resolve_patrol_beach_seg(ctx, seg_ai, cfg.use_onnx), false);
                                    turn_steer_mask = (vs.ocean.ocean_ratio >= 0.03)
                                                          ? extend_ocean_with_surf(vc_post.value.view(),
                                                                                   vs.ocean.mask_small.view(),
                                                                                   vs.pier_mask_small.view())
                                                          : Image{};
                                    turn_mask_view = turn_steer_mask.empty() ? vs.ocean.mask_small.view()
                                                                             : turn_steer_mask.view();
                                    now_side = detect_ocean_side(turn_mask_view);
                                } else {
                                    now_side = OceanSide::None;
                                }
                            } else {
                                now_side = OceanSide::None;
                            }
                        }
                    }
                }
                if (now_side != OceanSide::None && now_side != pre_turn_side) {
                    const auto post_ca = analyze_coastline(turn_mask_view, now_side, coast_track_offset);
                    // 压俯角复核：若掉头略过冲使车头斜指内陆 (|steer_err|>135px)，向新海侧微修拉平岸线，同时硬封顶总偏航 <=2020px(≈226°)。
                    if (post_ca.steer_err_x_720.has_value() && std::abs(*post_ca.steer_err_x_720) > 135.0 &&
                        !ctx.should_stop()) {
                        double trim_dx = std::clamp((*post_ca.steer_err_x_720) * 0.78, -215.0, 215.0);
                        const double projected = sent_yaw_dx + trim_dx;
                        if (std::abs(projected) > max_turn_net_px && std::abs(projected) > std::abs(sent_yaw_dx)) {
                            const double capped = std::copysign(max_turn_net_px, projected);
                            trim_dx = capped - sent_yaw_dx;
                        }
                        if (std::abs(trim_dx) >= 12.0) {
                            if (stick.drag_camera(trim_dx, 0.0, 4, 0.014, false)) {
                                sent_yaw_dx += trim_dx;
                                nav::record_cam_drag_yaw(nav, trim_dx);
                            }
                        }
                    }
                    side = now_side;
                    if (locked == OceanSide::None) locked = side;
                    uturn_ok = true;
                }
            }
        }
        // 画面看不到海或轻微受阻时，若已转够 65% 且扫海锁定了反侧，或净偏航位于有效半圈区间 [90%, max_uturn_accept_px]，
        // 或阶梯退让脱困 (recovery_level>=2) 已转足 >=80% 半圈，直接判掉头成功并严格翻到对侧！
        const bool completed_stepped_half_turn =
            (recovery_level >= 2) &&
            (std::abs(sent_yaw_dx) >= need_px * 0.80 && std::abs(sent_yaw_dx) <= max_uturn_accept_px);
        if (!uturn_ok &&
            ((locked != OceanSide::None && locked != pre_turn_side &&
              std::abs(sent_yaw_dx) >= need_px * 0.65 && std::abs(sent_yaw_dx) <= max_uturn_accept_px) ||
             (std::abs(sent_yaw_dx) >= need_px * 0.9 && std::abs(sent_yaw_dx) <= max_uturn_accept_px) ||
             completed_stepped_half_turn)) {
            uturn_ok = true;
            side = (locked != OceanSide::None && locked != pre_turn_side)
                       ? locked
                       : ((pre_turn_side == OceanSide::Left) ? OceanSide::Right : OceanSide::Left);
            if (locked == OceanSide::None) locked = side;
        }
        auto format_yaw_note = [&](OceanSide target_side_for_log) {
            const double yaw_deg_now = std::abs(sent_yaw_dx) * kDegPerPx;
            return "净偏航 " + std::to_string(static_cast<int>(std::lround(std::abs(sent_yaw_dx)))) +
                   "px≈" + std::to_string(static_cast<int>(std::lround(yaw_deg_now))) + "°，锁定=" +
                   side_cn(locked) + "，海面 " + side_cn(pre_turn_side) + " -> " + side_cn(target_side_for_log);
        };
        // 180° 掉头完成后严禁设置 contour_bump_boost_until (+65px 内陆偏移)，
        // 避免掉头后连续 6 秒把角色往干沙滩/内陆草坡硬推！（仅在内陆轻绕障碍成功后才短暂开启 3.5s）。
        if (!uturn_ok) {
            struct OceanFallbackSnap {
                bool valid = false;
                bool still_sees_ocean = false;
                OceanSide cur_side = OceanSide::None;
                double ocean_cx_norm = 0.5;
                bool has_ahead_coast = false;
                std::optional<double> steer_err_x;
                double ahead_water = 0.0;
                bool b3d_detected = false;
                double grass_ratio = 0.0;
            };
            const OceanSide opp_side =
                (pre_turn_side == OceanSide::Left) ? OceanSide::Right : OceanSide::Left;
            const double turn_dir = (pre_turn_side == OceanSide::Left) ? -1.0 : 1.0;

            auto probe_ocean_snap = [&]() -> OceanFallbackSnap {
                OceanFallbackSnap sn{};
                if (ctx.should_stop()) return sn;
                auto fc = ctx.frames->capture();
                if (!fc.ok() || fc.value.empty()) return sn;
                sn.valid = true;
                const ImageView ffv = fc.value.view();
                const CoastalSceneSegment fsc = segment_coastal_scene(ffv, seg_ai, ctx.mapper, cfg.use_onnx, resolve_patrol_beach_seg(ctx, seg_ai, cfg.use_onnx), false);
                sn.grass_ratio = fsc.inland_grass_ratio;
                if (fsc.ocean.ocean_ratio >= 0.025 || fsc.raw_deep_ocean_ratio >= 0.018 || fsc.on_tidal_flat) {
                    sn.still_sees_ocean = true;
                    Image fsurf = (fsc.ocean.ocean_ratio >= 0.02)
                                      ? extend_ocean_with_surf(ffv, fsc.ocean.mask_small.view(), fsc.pier_mask_small.view())
                                      : Image{};
                    const ImageView fmask = fsurf.empty() ? fsc.ocean.mask_small.view() : fsurf.view();
                    sn.cur_side = detect_ocean_side(fmask);
                    if (sn.cur_side == OceanSide::None) {
                        sn.cur_side = detect_ocean_side(fsc.ocean.mask_small.view());
                    }
                    // 计算海面质心横向归一化位置，区分角落微露海面与已摆正至期望侧的完整岸线。
                    if (!fmask.empty() && fmask.width() > 2 && fmask.height() > 2) {
                        double sum_x = 0.0;
                        int cnt = 0;
                        for (int y = 0; y < fmask.height(); ++y) {
                            const std::uint8_t* r = fmask.row(y);
                            for (int x = 0; x < fmask.width(); ++x) {
                                if (r[x] > 127) {
                                    sum_x += static_cast<double>(x);
                                    ++cnt;
                                }
                            }
                        }
                        if (cnt > 0) {
                            sn.ocean_cx_norm = (sum_x / static_cast<double>(cnt)) / static_cast<double>(fmask.width());
                        }
                    }
                    const auto fca = analyze_coastline(fmask, opp_side, coast_track_offset);
                    sn.has_ahead_coast = fca.has_ahead_coast;
                    sn.steer_err_x = fca.steer_err_x_720;
                    sn.ahead_water = fca.ahead_corridor_water_ratio;
                    const auto fb3d = detect_close_3d_boulder_block(ffv, fmask, fsc.pier_mask_small.view());
                    sn.b3d_detected = fb3d.detected;
                }
                return sn;
            };

            // 先观测当前画面是否仍可见海面：多指模式严禁在掉头未完成时倒退跑进草地！
            // 若无海面或角度不足，直接原地用 drag_camera 补齐至热更新 uturn_fallback_yaw_px (≈180°) 并翻侧。
            OceanFallbackSnap snap = probe_ocean_snap();
            if (!snap.still_sees_ocean) {
                if (snap.valid && stick.is_multitouch() && pre_turn_side != OceanSide::None && !ctx.should_stop()) {
                    const double target_180 = std::copysign(pier_tuning.uturn_fallback_yaw_px,
                                                            (std::abs(sent_yaw_dx) >= 80.0) ? sent_yaw_dx : turn_dir);
                    double rem = target_180 - sent_yaw_dx;
                    while (std::abs(rem) >= 12.0 && !ctx.should_stop()) {
                        const double seg = std::clamp(rem, -215.0, 215.0);
                        if (!stick.drag_camera(seg, 0.0, 5, 0.012, false)) break;
                        sent_yaw_dx += seg;
                        nav::record_cam_drag_yaw(nav, seg);
                        rem -= seg;
                        ctx.clock->sleep_s(0.03);
                    }
                    if (!ctx.should_stop() && std::abs(sent_yaw_dx) >= need_px * 0.85) {
                        side = opp_side;
                        last_known_side = side;
                        coastal_tracker.reset(side);
                        ++res.turnarounds;
                        detail::emit_info(ctx, "原地直接补转完成 180° 掉头（累计 " +
                                                   std::to_string(res.turnarounds) + " 次，" + format_yaw_note(side) +
                                                   "），当前海面在" + side_cn(side));
                        last_turn_t = ctx.clock->now_s();
                        lost_coast_streak = 0;
                        stall_ticks = 0;
                        bypass_stage = 0;
                        boulder_streak = 0;
                        close_boulder_sec = 0.0;
                        boulder_miss_grace = 0;
                        last_boulder_pressure_t = -1e9;
                        stall_grace_until = ctx.clock->now_s() + 1.5;
                        place_history.clear();
                        place_warned = false;
                        place_reseated_since_progress = false;
                        place_reseat_wall_t = -1e9;
                        post_reseat_fwd_count = 0;
                        beach_guard_history.clear();
                        last_step_had_fwd_scroll = false;
                        progress_since_last_bg = false;
                        prev_raw_ocean_dist_px.reset();
                        return true;
                    }
                }
                if (std::abs(sent_yaw_dx) >= 20.0 && std::abs(sent_yaw_dx) < need_px * 0.80 && !ctx.should_stop()) {
                    if (stick.drag_camera(-sent_yaw_dx, 0.0, 6, 0.014, false)) {
                        nav::record_cam_drag_yaw(nav, -sent_yaw_dx);
                        sent_yaw_dx = 0.0;
                    }
                }
                (void)walk_coastal_guarded(ctx, stick, nav, VirtualJoystick::kPi * 0.5, 0.50, pre_turn_side,
                                           coast_track_offset, false, false, false, false, 0.06, 0.12, 3,
                                           nullptr, false, seg_ai);
                side = OceanSide::None;
                coastal_tracker.reset(side);
                snap = probe_ocean_snap();
            } else {
                side = OceanSide::None;
                coastal_tracker.reset(side);
            }

            if (snap.still_sees_ocean && !ctx.should_stop()) {
                const double kMaxTurnNetYawPx = max_turn_net_px;
                const double kMinEffectiveTurnPx = std::min(480.0, half_turn_px * 0.45);
                const double min_under_turn_px = need_px * 0.75;
                double recovery_yaw_sent_abs = 0.0;

                // 闭环视觉补转（最多 5 步，总净偏航硬封顶 <=max_turn_net_px）：
                // 若 sent_yaw_dx 已归零或未转足 75% 半圈，严禁 0px 不调用 drag_camera 即修改 ocean_side 宣称翻侧！
                for (int adj = 0; adj < 5 && !ctx.should_stop(); ++adj) {
                    const bool under_turned = (std::abs(sent_yaw_dx) < min_under_turn_px);
                    const bool need_min_real_drag =
                        under_turned && (std::abs(sent_yaw_dx) < kMinEffectiveTurnPx || recovery_yaw_sent_abs < 200.0);
                    const bool on_wrong_or_center_side =
                        (pre_turn_side != OceanSide::None) &&
                        (snap.cur_side == pre_turn_side || snap.cur_side == OceanSide::None);
                    const bool ocean_too_centered_for_opp =
                        (snap.cur_side == opp_side) &&
                        ((opp_side == OceanSide::Left && snap.ocean_cx_norm >= 0.30) ||
                         (opp_side == OceanSide::Right && snap.ocean_cx_norm <= 0.70));
                    const bool coast_aligned_cleanly =
                        (snap.cur_side == opp_side) && snap.has_ahead_coast &&
                        (snap.ahead_water < 0.24) && !snap.b3d_detected &&
                        (snap.grass_ratio < 0.22) && !ocean_too_centered_for_opp &&
                        (!snap.steer_err_x.has_value() || std::abs(*snap.steer_err_x) <= 135.0);

                    if (!need_min_real_drag && !on_wrong_or_center_side && coast_aligned_cleanly) {
                        break;
                    }

                    double step_dx = 0.0;
                    if (on_wrong_or_center_side) {
                        // 海面仍在原侧或正中：沿目标反侧方向稳步补转，直到海面翻到新期望侧。
                        step_dx = turn_dir * std::min(380.0, half_turn_px * 0.30);
                    } else if (need_min_real_drag || ocean_too_centered_for_opp ||
                               snap.b3d_detected || snap.grass_ratio >= 0.22 || !snap.has_ahead_coast) {
                        // 海面虽已落在对侧边角（如星草角左上角露海）但镜头尚未完成真实掉头旋转或仍斜对崖壁/巨石：
                        // 必须沿 turn_dir 实发有效 drag_camera 把海面摆正到新期望侧并将开阔海岸转入正前方。
                        double mag = std::min(320.0, half_turn_px * 0.28);
                        if (snap.steer_err_x.has_value() && (*snap.steer_err_x * turn_dir) > 0.0) {
                            mag = std::clamp(std::abs(*snap.steer_err_x) * 1.05, 180.0, std::min(360.0, half_turn_px * 0.32));
                        }
                        step_dx = turn_dir * mag;
                    } else if (snap.steer_err_x.has_value() && std::abs(*snap.steer_err_x) > 135.0) {
                        step_dx = std::clamp((*snap.steer_err_x) * 0.78, -215.0, 215.0);
                    } else {
                        break;
                    }

                    const double projected = sent_yaw_dx + step_dx;
                    if (std::abs(projected) > kMaxTurnNetYawPx && std::abs(projected) > std::abs(sent_yaw_dx)) {
                        step_dx = std::copysign(kMaxTurnNetYawPx, projected) - sent_yaw_dx;
                    }
                    if (std::abs(step_dx) < 20.0) {
                        break;
                    }
                    if (!stick.drag_camera(step_dx, 0.0, 5, 0.014, false)) {
                        break;
                    }
                    sent_yaw_dx += step_dx;
                    recovery_yaw_sent_abs += std::abs(step_dx);
                    nav::record_cam_drag_yaw(nav, step_dx);
                    ctx.clock->sleep_s(0.045);

                    const OceanFallbackSnap next_snap = probe_ocean_snap();
                    if (next_snap.valid) {
                        snap = next_snap;
                    }
                    if (!snap.still_sees_ocean) {
                        break;
                    }
                }

                // 仅当确实执行了有效视角旋转（杜绝 0px 伪补转）且画面仍可见海面（且未明确停在原旧侧）时才允许锁定新侧交回巡海。
                const bool visible_still_old_side =
                    (pre_turn_side != OceanSide::None && snap.cur_side == pre_turn_side);
                const bool effective_turn_done =
                    snap.still_sees_ocean && !visible_still_old_side &&
                    (std::abs(sent_yaw_dx) >= kMinEffectiveTurnPx) &&
                    (recovery_yaw_sent_abs >= 240.0 || std::abs(sent_yaw_dx) >= min_under_turn_px);
                if (effective_turn_done) {
                    side = (snap.cur_side != OceanSide::None && snap.cur_side != pre_turn_side)
                               ? snap.cur_side
                               : ((locked != OceanSide::None && locked != pre_turn_side) ? locked : opp_side);
                    coastal_tracker.reset(side);
                    detail::emit_info(ctx, "掉头角度偏小（" + format_yaw_note(side) +
                                               "），但当前画面仍可见海面，跳过地图寻路直接补转并锁" +
                                               side_cn(side) + "继续巡海");
                    last_turn_t = ctx.clock->now_s();
                    lost_coast_streak = 0;
                    stall_grace_until = ctx.clock->now_s() + 1.5;
                    place_history.clear();
                    place_warned = false;
                    place_reseated_since_progress = false;
                    place_reseat_wall_t = -1e9;
                    post_reseat_fwd_count = 0;
                    beach_guard_history.clear();
                    close_boulder_sec = 0.0;
                    boulder_miss_grace = 0;
                    last_boulder_pressure_t = -1e9;
                    last_step_had_fwd_scroll = false;
                    progress_since_last_bg = false;
                    prev_raw_ocean_dist_px.reset();
                    return true;
                }
            }
            if (snap.valid && !snap.still_sees_ocean && force_inland_180 && !ctx.should_stop()) {
                // 误入内陆草地且彻底无海面（即便伺服超时回正后仍无海）：严禁停在 0px 清空 side 继续往内陆走！
                // 强制按对称方向实打实转足 half_turn_px (≈180°) 翻侧，交由上层沿新正前方试探走出内陆。
                const double kInlandRetreatYawPx = half_turn_px;
                const double target_yaw = (std::abs(sent_yaw_dx) >= half_turn_px * 0.25)
                                              ? std::copysign(kInlandRetreatYawPx, sent_yaw_dx)
                                              : (turn_dir * kInlandRetreatYawPx);
                drag_yaw_segmented(target_yaw - sent_yaw_dx, 4, 0.012);
                if (!ctx.should_stop() && std::abs(sent_yaw_dx) >= half_turn_px * 0.92) {
                    side = opp_side;
                    coastal_tracker.reset(side);
                    ++res.turnarounds;
                    detail::emit_info(ctx, "内陆彻底无海强制完成 180° 折返（累计 " +
                                               std::to_string(res.turnarounds) + " 次，" + format_yaw_note(side) +
                                               "），沿新正前方试探返岸……");
                    last_turn_t = ctx.clock->now_s();
                    lost_coast_streak = 0;
                    stall_ticks = 0;
                    bypass_stage = 0;
                    boulder_streak = 0;
                    close_boulder_sec = 0.0;
                    boulder_miss_grace = 0;
                    last_boulder_pressure_t = -1e9;
                    stall_grace_until = ctx.clock->now_s() + 1.5;
                    place_history.clear();
                    place_warned = false;
                    place_reseated_since_progress = false;
                    place_reseat_wall_t = -1e9;
                    post_reseat_fwd_count = 0;
                    beach_guard_history.clear();
                    last_step_had_fwd_scroll = false;
                    progress_since_last_bg = false;
                    prev_raw_ocean_dist_px.reset();
                    return true;
                }
            }
            detail::emit_warn(ctx, "掉头未完成（" + format_yaw_note(side) + "），转退让/地图");
            last_turn_t = ctx.clock->now_s();
            // 失败后不再连续重试同一个无效掉头；优先地图返海，再尝试 #468 有界 1.5s 后退重扫自救，防木码头遮挡误停。
            if (!ctx.should_stop() && (deadline - ctx.clock->now_s()) >= 8.0 &&
                run_map_nav_to_coast("掉头未完成，启用地图寻路返回海边……", /*ignore_cooldown=*/true) !=
                    MapCoastNavOutcome::NotRun) {
                return false;
            }
            if (try_lost_coast_backoff_rescan()) {
                return true;
            }
            if (pre_turn_side != OceanSide::None && side == OceanSide::None) {
                side = (std::abs(sent_yaw_dx) >= need_px * 0.65)
                           ? ((pre_turn_side == OceanSide::Left) ? OceanSide::Right : OceanSide::Left)
                           : pre_turn_side;
                last_known_side = side;
                coastal_tracker.reset(side);
            }
            stall_grace_until = ctx.clock->now_s() + 0.8;
            return false;
        }
        coastal_tracker.reset(side);
        ++res.turnarounds;
        detail::emit_info(ctx, "海岸掉头完成（累计 " + std::to_string(res.turnarounds) + " 次，" +
                                   format_yaw_note(side) + "），当前海面在" + side_cn(side));
        last_turn_t = ctx.clock->now_s();
        pier_bypass_cooldown_until = -1e9;
        pier_cooldown_from_failure = false;
        lost_coast_streak = 0;
        stall_ticks = 0;
        bypass_stage = 0;
        boulder_streak = 0;
        close_boulder_sec = 0.0;
        boulder_miss_grace = 0;
        last_boulder_pressure_t = -1e9;
        last_step_had_fwd_scroll = false;
        last_orb_real_progress_t = -1e9;
        progress_since_last_bg = false;
        place_reseated_since_progress = false;
        place_reseat_wall_t = -1e9;
        post_reseat_fwd_count = 0;
        beach_guard_streak = 0;
        beach_guard_history.clear();
        turn_in_place_ticks = 0;
        pier_seen_ticks = 0;
        pier_under_feet_streak = 0;
        walk_yaw_accum_dx = 0.0;
        quick_stall_streak = 0;
        last_stall_walk_s = -1e9;
        nav_trk.recovery_stalls = 0;
        nav_trk.recovery_cooldown_until = -1e9;
        // 180° 掉头后背景与前进方向已反转，必须清空旧朝向 ORB 样本并给足 2.0s 起步宽限，
        // 否则 match_shore_progress 会拿反方向旧帧误判未前进而 30s 内再次掉头推翻。
        place_history.clear();
        place_warned = false;
        place_reseated_since_progress = false;
        place_reseat_wall_t = -1e9;
        post_reseat_fwd_count = 0;
        last_place_sample_walk = walk_time_s;
        stall_grace_until = ctx.clock->now_s() + 1.5;
        // 09-D: 掉头仅改变朝向并非前向推进，严禁无条件刷新 last_confirmed_fwd_progress_t（由 stall_grace_until 提供掉头后起步宽限）。
        idle_joy_streak = 0;
        idle_joy_reseat_streak = 0;
        unconfirmed_walk_s = 0.0;
        unconfirmed_post_reseat_s = 0.0;
        unconfirmed_reseated = false;
        prev_ahead_x.reset();
        prev_raw_ocean_dist_px.reset();
        nav_trk.reset(ctx.clock->now_s());
        return true;
    };

    auto sync_sprint_rearm_on_stick_drop = [&]() {
        if (!cfg.effective_continuous_sprint()) {
            sprint_state.needs_rearm = false;
            sprint_state.last_visual_sprinting = false;
            sprint_state.fired_in_current_hold = false;
            stick.set_sprinting_state(false);
            return;
        }
        const bool outer_held = stick.is_move_outer_ring_held(kSprintMinOuterRatio);
        const std::uint64_t cur_gen = stick.move_hold_generation();
        if (!outer_held) {
            sprint_state.needs_rearm = true;
            sprint_state.last_visual_sprinting = false;
            sprint_state.fired_in_current_hold = false;
            sprint_state.same_gen_dark_taps = 0;
            stick.set_sprinting_state(false);
        } else if (cur_gen != sprint_state.last_hold_gen) {
            sprint_state.needs_rearm = true;
            sprint_state.fired_in_current_hold = false;
            sprint_state.same_gen_dark_taps = 0;
        }
    };

    auto update_continuous_sprint = [&](const ImageView& frame,
                                        bool allow_sprint_now,
                                        bool pier_early_warning_now,
                                        bool& out_vis_spr,
                                        bool& out_fired) {
        out_vis_spr = false;
        out_fired = false;
        if (!cfg.effective_continuous_sprint()) {
            sprint_state.needs_rearm = false;
            sprint_state.last_visual_sprinting = false;
            sprint_state.fired_in_current_hold = false;
            sprint_state.same_gen_dark_taps = 0;
            stick.set_sprinting_state(false);
            return;
        }
        const bool outer_held = stick.is_move_outer_ring_held(kSprintMinOuterRatio);
        const std::uint64_t cur_gen = stick.move_hold_generation();
        if (!outer_held) {
            sprint_state.needs_rearm = true;
            sprint_state.last_visual_sprinting = false;
            sprint_state.fired_in_current_hold = false;
            sprint_state.same_gen_dark_taps = 0;
            stick.set_sprinting_state(false);
            return;
        }
        if (cur_gen != sprint_state.last_hold_gen) {
            sprint_state.last_hold_gen = cur_gen;
            sprint_state.needs_rearm = true;
            sprint_state.fired_in_current_hold = false;
            sprint_state.same_gen_dark_taps = 0;
        }
        if (!stick.is_multitouch()) {
            stick.set_sprinting_state(false);
            return;
        }

        const bool visual_sprinting = detect_is_sprinting(frame, *ctx.mapper);
        out_vis_spr = visual_sprinting;
        if (visual_sprinting) {
            // 已检测到黄色光波：确认处于疾跑中，绝不再点击 sprint_button 防止双击误关。
            sprint_state.needs_rearm = false;
            sprint_state.last_visual_sprinting = true;
            sprint_state.fired_in_current_hold = false;
            sprint_state.same_gen_dark_taps = 0;
            sprint_state.consecutive_blind_reseats = 0;
            sprint_state.blind_reseat_cooldown_until = -1e9;
            stick.set_sprinting_state(true);
            return;
        }

        if (sprint_state.last_visual_sprinting) {
            // 黄色光波由亮转灭（如碰障停步或游戏退出疾跑），立即标记待重开。
            sprint_state.needs_rearm = true;
        }
        sprint_state.last_visual_sprinting = false;
        stick.set_sprinting_state(false);

        // 临桥早警期间严禁触发 blind_tap_recover 重按或补点疾跑，杜绝高速直冲木码头坡道。
        if (pier_early_warning_now) {
            return;
        }

        const double sprint_now = ctx.clock->now_s();
        const double full_since = stick.move_full_outer_since_s();
        const double full_hold_s = (full_since >= 0.0) ? std::max(0.0, sprint_now - full_since) : 0.0;
        const double since_last_tap =
            (sprint_now >= sprint_state.last_tap_s) ? (sprint_now - sprint_state.last_tap_s) : kSprintTapDebounceS;
        if (allow_sprint_now && full_hold_s >= kSprintFullHoldSettleS && since_last_tap >= kSprintTapDebounceS) {
            if (sprint_state.same_gen_dark_taps >= kSprintMaxDarkTapsPerGen) {
                // 同一持杆代次连续点按疾跑 >=2 次仍未见黄光：立即停止继续盲点；
                // 若同时已连续 >=1.2s 未观测到有效前向位移（覆盖原地静止与相机偏航伪运动），
                // 则高度怀疑游戏侧左摇杆已断触丢失，主动抬起镜头指与左摇杆并校准重按外圈自愈，
                // 而角色正常前进且仅疾跑图标未亮时保持不断触左摇杆。
                const double no_fwd_s = std::max(0.0, sprint_now - last_confirmed_fwd_progress_t);
                if (no_fwd_s >= 2.0 && sprint_now >= sprint_state.blind_reseat_cooldown_until) {
                    detail::emit_warn(ctx, "同代次连续 " + std::to_string(sprint_state.same_gen_dark_taps) +
                                               " 次点按疾跑仍未亮黄光（gen=" + std::to_string(cur_gen) +
                                               "），停止盲点并主动松杆校准重按左摇杆自愈……");
                    const double resume_angle = stick.current_angle_rad();
                    stick.release_camera(TouchReleaseReason::Interact);
                    stick.release_move(TouchReleaseReason::Interact);
                    Image blind_reseat_frame;
                    if (ctx.frames && !ctx.should_stop()) {
                        if (auto rc = ctx.frames->capture(); rc.ok() && !rc.value.empty()) {
                            (void)dismiss_photo_mode_if_open(ctx, rc.value.view(), &stick);
                            (void)stick.calibrate_from_frame(rc.value.view());
                            blind_reseat_frame = std::move(rc.value);
                        }
                    }
                    if (!ctx.should_stop()) {
                        (void)stick.reseat(resume_angle, 1.0, 0.04);
                    }
                    // 02-03: 保存盲点重按后的新鲜基线帧并置本拍跳过标记，防止循环末被旧 cap 覆写或同拍穿入停滞判断。
                    prev_frame = blind_reseat_frame.empty() ? Image{} : std::move(blind_reseat_frame);
                    last_motion_t = ctx.clock->now_s();
                    walk_yaw_accum_dx = 0.0;
                    prev_frame_refreshed_this_tick = true;
                    sprint_state.last_hold_gen = stick.move_hold_generation();
                    sprint_state.same_gen_dark_taps = 0;
                    sprint_state.needs_rearm = true;
                    sprint_state.fired_in_current_hold = false;
                    sprint_state.last_tap_s = ctx.clock->now_s();
                    last_confirmed_fwd_progress_t = sprint_state.last_tap_s;
                    unconfirmed_walk_s = 0.0;
                    unconfirmed_post_reseat_s = 0.0;
                    unconfirmed_reseated = false;
                    idle_joy_streak = 0;
                    ++sprint_state.consecutive_blind_reseats;
                    if (sprint_state.consecutive_blind_reseats >= kSprintMaxConsecutiveBlindReseats) {
                        sprint_state.blind_reseat_cooldown_until =
                            ctx.clock->now_s() + kSprintBlindReseatCooldownS;
                        sprint_state.consecutive_blind_reseats = 0;
                    }
                    PETIT_DBG_LOG(ctx, "[SPRINT] blind_tap_recover old_gen=" + std::to_string(cur_gen) +
                                           " new_gen=" + std::to_string(sprint_state.last_hold_gen) +
                                           " hold_ms=" +
                                           std::to_string(static_cast<int>(std::lround(full_hold_s * 1000.0))));
                    return;
                }
                // 角色正在正常前向移动（no_fwd_s < 1.2s），说明左摇杆并未断触，只是此前补点被弯道/碰撞吞掉；
                // 静默冷却满 1.4s 后解除本次同代次盲点锁，允许重新点按疾跑，避免整段长巡航一直慢走。
                if (since_last_tap < 1.4) {
                    return;
                }
                sprint_state.same_gen_dark_taps = 0;
            }
            // 保持左指外圈满推不断触，用副触点（contact 2）点击一次右下角跑步按钮。
            [[maybe_unused]] const bool rearm_before_tap = sprint_state.needs_rearm;
            if (stick.tap_slot("sprint_button", 0.055, /*resume_move=*/true)) {
                const double tapped_now = ctx.clock->now_s();
                sprint_state.last_tap_s = tapped_now;
                sprint_state.last_sprint_tap_s = tapped_now;
                sprint_state.fired_in_current_hold = true;
                ++sprint_state.tap_count;
                ++sprint_state.same_gen_dark_taps;
                out_fired = true;
                stick.set_sprinting_state(true);
                PETIT_DBG_LOG(ctx, "[SPRINT] cfg_spr=1 vis_spr=0 rearm=" +
                                       std::to_string(rearm_before_tap ? 1 : 0) +
                                       " fired=1 hold_ms=" +
                                       std::to_string(static_cast<int>(std::lround(full_hold_s * 1000.0))) +
                                       " gen=" + std::to_string(cur_gen) +
                                       " dark_taps=" + std::to_string(sprint_state.same_gen_dark_taps) +
                                       " taps=" + std::to_string(sprint_state.tap_count));
            }
        }
    };

#ifdef PETIT_DEBUG_LOG
    double dbg_total_fish_s = 0.0;
    int dbg_fish_skipped_sector = 0;
    int dbg_fish_skipped_lost = 0;
#endif
    while (ctx.clock->now_s() < deadline && !ctx.should_stop()) {
        if (map_nav_fatal) break;
        // 纯巡逻模式下绝不按渔获条数或无渔获计时提前终止，只遵循巡逻时长与手动停止。
        if (!cfg.patrol_only && eff_max_catches > 0 && res.total_catches >= eff_max_catches) {
            res.message = "已达目标上鱼数（" + std::to_string(res.total_catches) + " 条）";
            detail::emit_info(ctx, "已满足停止条件（" + res.message + "），海岸巡海钓鱼安全收尾");
            break;
        }
        const ImageView last_nc_view = last_tick_frame.empty() ? ImageView{} : last_tick_frame.view();
        if (!cfg.patrol_only) {
            no_catch_alert.sync_paused_total(route_metrics.paused_s());
            no_catch_alert.tick(ctx, ctx.clock->now_s());
        }
        if (const auto nc_rc = check_no_catch_timeout(last_tick_frame.empty() ? nullptr : &last_nc_view);
            nc_rc == NoCatchCheckOutcome::StopGoal || nc_rc == NoCatchCheckOutcome::StopAbort) {
            break;
        } else if (nc_rc == NoCatchCheckOutcome::Recovered) {
            continue;
        }

        auto cap = ctx.frames->capture();
        if (!cap.ok()) { res.ok = false; res.message = "截屏失败: " + cap.error; break; }
        const ImageView fv = cap.value.view();
        const double now = ctx.clock->now_s();
        const double frame_age_s = std::max(0.0, now - prev_tick_t);
        stick.set_frame_age_ms(frame_age_s * 1000.0);
        const bool walked_prev_tick = prev_tick_walked;
        if (walked_prev_tick) {
            walk_time_s += std::clamp(now - prev_tick_t, 0.0, 1.0);
        }
        prev_tick_t = now;
        prev_tick_walked = false;
        bool did_nav_recovery = false;
        bool nav_did_discrete_step = false;
        bool commanded_walk = false;
        bool frame_vis_sprinting_known = false;
        bool frame_vis_sprinting = false;
        prev_frame_refreshed_this_tick = false;
        double tick_cam_yaw_dx = 0.0;
        double walk_angle = -VirtualJoystick::kPi * 0.5;
        double walk_mag = 0.0;
        sync_sprint_rearm_on_stick_drop();
        // Leaving map-guided steering must not freeze the minimap. Passive
        // odometry never opens the map or changes the visual steering policy.
        const bool track_pose = coast_patrol_use_map_nav || nav.has_map_anchor();
        if (track_pose) nav_trk.begin_tick(cap.value, now, !coast_patrol_use_map_nav);
        if (!startup_joy_calibrated) {
            startup_joy_calibrated = true;
            (void)stick.calibrate_from_frame(fv);
        }

        if (dismiss_photo_mode_if_open(ctx, fv, &stick)) {
            detail::emit_warn(ctx, "检测到误触进入拍照模式，已自动点击右上角退出返回巡海");
            (void)lock_top_down_pitch(ctx, stick, 3);
            last_pitch_t = ctx.clock->now_s();
            joy_zero_shift_ticks = 0;
            joy_reseated_since_move = false;
            prev_frame = {};
            place_history.clear();
            stall_grace_until = last_pitch_t + 1.5;
            if (nav.active()) nav_trk.reset(last_pitch_t);
            continue;
        }

        if (detail::dismiss_incoming_call_if_present(ctx, fv, last_call_check_t, 1.5) && !stick.is_multitouch()) {
            stick.release_move();
        }
        if (const auto nr = net_guard.check_throttled(
                ctx, fv, &stick, 2.0, /*require_visual_hint=*/true, /*unconditional_ocr_interval_s=*/8.0);
            !nr.ok_to_continue()) {
            res.ok = false;
            res.error_code = nr.error_code;
            if (nr.is_fatal()) {
                network_fatal_triggered = true;
                res.interrupt_reason = "network_fatal";
            }
            res.message = nr.error_code.empty() ? nr.message : ("[" + nr.error_code + "] " + nr.message);
            session_interrupted = true;
            break;
        } else if (nr.recovered()) {
            no_catch_timer.sync_external_paused_total(route_metrics.paused_s());
            hud_missing_since = -1.0;
            hud_no_ocean_since = -1.0;
            lost_coast_streak = 0;
            unknown_side_scan_fails = 0;
            (void)lock_top_down_pitch(ctx, stick, 4);
            last_pitch_t = ctx.clock->now_s();
            prev_frame = {};
            place_history.clear();
            stall_grace_until = last_pitch_t + 2.0;
            if (nav.active()) nav_trk.reset(last_pitch_t);
            continue;
        }
        if (detail::dismiss_friend_summary_if_present(ctx, fv, last_friend_popup_t, 1.2)) {
            stick.release_move();
            (void)lock_top_down_pitch(ctx, stick, 4);
            last_pitch_t = ctx.clock->now_s();
            prev_frame = {};
            if (nav.active()) nav_trk.reset(last_pitch_t);
            continue;
        }
        if ((now - last_dlg_check_t) >= 3.0) {
            last_dlg_check_t = now;
            const auto rec = recover_from_accidental_dialogue(ctx, &stick, 12.0, /*relock_pitch_after=*/true, &fv);
            if (rec.was_blocked) {
                last_pitch_t = ctx.clock->now_s();
                prev_frame = {};
                nav_trk.reset(last_pitch_t);
                continue;
            }
        }
        // 俯视角净抬升保护：若有轻抬头遗留净抬升且稳态巡航满 18s（且未按住右手镜头），自动补压回俯视；
        // 另外沿用 12s 周期在空闲镜头间隙补压俯角（+110px），彻底杜绝长期巡航视角漂平影响鱼影识别。
        const double guard_press_px = pitch_guard.poll_periodic_relock_px(
            now, stick.is_camera_held(), side != OceanSide::None && lost_coast_streak == 0);
        if (guard_press_px > 0.5) {
            (void)stick.drag_camera(0.0, guard_press_px, 4, 0.014, /*resume_move=*/true);
            last_pitch_t = ctx.clock->now_s();
        } else if ((now - last_pitch_t) >= 12.0) {
            (void)stick.drag_camera(0.0, 110.0, 3, 0.012, /*resume_move=*/true);
            last_pitch_t = now;
            pitch_guard.reset();
        }
        if (!cfg.patrol_only && check_bag_full(ctx, fv)) {
            res.interrupt_reason = "bag_full";
            res.message = "背包已满或工具损坏，停止海岸巡海钓鱼";
            session_interrupted = true;
            detail::emit_warn(ctx, res.message);
            break;
        }
        // 开局先确保手持钓竿，避免空手态下 is_idle_hud=false 阻断紧随其后的自动补食预检。
        if (!startup_rod_checked) {
            startup_rod_checked = true;
            if (!cfg.patrol_only && ctx.hud_probe && !ctx.hud_probe->is_rod_equipped(fv, *ctx.mapper)) {
                stick.release_move();
                detail::ensure_rod_equipped(ctx, fv);
                prev_frame = {};
                if (nav.active()) nav_trk.reset(ctx.clock->now_s());
                continue;
            }
        }
        bool ate_now = false;
        if (!cfg.patrol_only && !ensure_stamina_ok(ctx, stick, fv, cfg.auto_eat, res.eat_attempts, &ate_now)) {
            res.interrupt_reason = "stamina_empty";
            res.message = "体力不足且无法自动补食，停止海岸巡海";
            session_interrupted = true;
            detail::emit_warn(ctx, res.message);
            break;
        }
        // 吃完食物后 fv 还是吃之前的旧帧：鱼影可能已游走、prev_frame 也停在旧画面，
        // 直接往下走会把眼前刚游过来的鱼当噪声跳过。重新取帧并清掉上一帧基线再继续。
        if (ate_now) {
            prev_frame = {};
            place_history.clear();
            if (nav.active()) nav_trk.reset(ctx.clock->now_s());
            detail::emit_info(ctx, "已补食恢复体力，重新取帧继续巡海钓鱼");
            continue;
        }
        // 开局独立校验：取消左侧备忘录任务追踪（防挡左侧渔获提示与视野）；右上角「络米足迹」亮起自动领取。
        if (!startup_memo_checked && !ctx.should_stop()) {
            startup_memo_checked = true;
            if (detail::maybe_untrack_left_memo(ctx, fv)) {
                (void)lock_top_down_pitch(ctx, stick, 4);
                last_pitch_t = ctx.clock->now_s();
                prev_frame = {};
                place_history.clear();
                stall_grace_until = last_pitch_t + 2.0;
                if (nav.active()) nav_trk.reset(last_pitch_t);
                continue;
            }
        }
        if (is_map_overlay_frame(fv)) {
            stick.release_move();
            detail::emit_warn(ctx, "巡海主循环检测到残留大地图界面，立即关闭返回主世界");
            (void)recover_from_accidental_dialogue(ctx, &stick, 6.0, /*relock_pitch_after=*/false, &fv);
            prev_frame = {};
            if (nav.active()) nav_trk.reset(ctx.clock->now_s());
            continue;
        }
        if (cfg.effective_auto_claim_footprints() && !ctx.should_stop() && ctx.clock->now_s() < deadline &&
            (!startup_fp_checked || (now - last_fp_poll_t) >= 3.0)) {
            const FootprintsBoundaryKind boundary =
                startup_fp_checked ? FootprintsBoundaryKind::PatrolGap : FootprintsBoundaryKind::Startup;
            startup_fp_checked = true;
            last_fp_poll_t = now;
            const auto fp_r = detail::maybe_claim_hud_footprints_scheduled(ctx, fv, fp_state, boundary);
            res.footprints_claimed = fp_state.total_claimed;
            if (fp_r.triggered && !ctx.should_stop()) {
                stick.release_move();
                if (!fp_r.returned_to_hud) {
                    res.message = "足迹领奖后未能确认返回主世界 HUD，安全停止巡海防界面误操作";
                    session_interrupted = true;
                    detail::emit_warn(ctx, res.message);
                    break;
                }
                (void)lock_top_down_pitch(ctx, stick, 4);
                last_pitch_t = ctx.clock->now_s();
                prev_frame = {};
                place_history.clear();
                stall_grace_until = last_pitch_t + 2.0;
                if (nav.active()) nav_trk.reset(last_pitch_t);
                continue;
            }
        }

        const double seg_t0 = ctx.clock->now_s();
        CoastalSceneSegment scene = segment_coastal_scene(fv, seg_ai, ctx.mapper, cfg.use_onnx, resolve_patrol_beach_seg(ctx, seg_ai, cfg.use_onnx), false);
        filter_pier_mask_by_texture(fv, scene, pier_tuning);
        funnel.record_stage_s(FunnelStage::Recognition, std::max(0.0, ctx.clock->now_s() - seg_t0));
        if (!logged_seg_source) {
            logged_seg_source = true;
            detail::emit_info(ctx, std::string("海岸分割后端：coastal_seg=") +
                                       (scene.used_coastal_seg_onnx
                                            ? std::string("onnx")
                                            : (std::string("fallback(") +
                                               coastal_seg_fallback_reason_to_string(scene.fallback_reason) + ")")) +
                                       "，贴岸目标偏移=" +
                                       std::to_string(static_cast<int>(std::lround(coast_track_offset))) + "px");
        }
        const OceanSegmentResult& ocean = scene.ocean;
        const Image& pier_mask = scene.pier_mask_small;
        // 顶号/断线弹窗仅遮挡屏幕中央、周边海域仍可见，因此 4s 无视觉门控复查必须与 raw_deep_ocean_ratio 解耦；
        // 仅 90s 无 HUD 交回重启队列与加载过场跳过继续要求无深海，避免海面正常巡航误判。
        if (ctx.hud_probe != nullptr && ctx.mapper != nullptr) {
            const bool hud_ready = ctx.hud_probe->is_idle_hud(fv, *ctx.mapper);
            const bool loading_frame = !hud_ready && is_loading_transition_frame(fv);
            if (loading_frame) {
                // 过场黑屏/白屏加载期不计入无鱼获时长。
                no_catch_timer.deduct(std::clamp(frame_age_s, 0.0, 10.0));
            }
            if (!hud_ready) {
                if (hud_missing_since < 0.0) hud_missing_since = now;
                if ((now - hud_missing_since) >= 4.0 && (now - last_hud_net_check_t) >= 5.0) {
                    last_hud_net_check_t = now;
                    const auto nr = net_guard.check_and_recover(ctx, fv, &stick, /*require_visual_hint=*/false);
                    if (!nr.ok_to_continue()) {
                        res.ok = false;
                        res.error_code = nr.error_code;
                        if (nr.is_fatal()) {
                            network_fatal_triggered = true;
                            res.interrupt_reason = "network_fatal";
                        }
                        res.message = nr.error_code.empty() ? nr.message : ("[" + nr.error_code + "] " + nr.message);
                        session_interrupted = true;
                        break;
                    }
                    if (nr.recovered()) {
                        no_catch_timer.sync_external_paused_total(route_metrics.paused_s());
                        hud_missing_since = -1.0;
                        hud_no_ocean_since = -1.0;
                        lost_coast_streak = 0;
                        unknown_side_scan_fails = 0;
                        (void)lock_top_down_pitch(ctx, stick, 4);
                        last_pitch_t = ctx.clock->now_s();
                        prev_frame = {};
                        place_history.clear();
                        stall_grace_until = last_pitch_t + 2.0;
                        if (nav.active()) nav_trk.reset(last_pitch_t);
                        continue;
                    }
                }
                if (scene.raw_deep_ocean_ratio <= 0.0) {
                    if (hud_no_ocean_since < 0.0) hud_no_ocean_since = now;
                    if ((now - hud_no_ocean_since) >= 90.0) {
                        map_nav_fatal = true;
                        res.ok = false;
                        res.interrupt_reason = "hud_lost";
                        res.message = "游戏重启/掉线，交回队列重跑 PetitStartApp";
                        detail::emit_warn(ctx, "连续 90s 无主世界 HUD 且视野无深海，判定游戏重启/掉线，交回队列重跑 PetitStartApp");
                        break;
                    }
                    if (loading_frame) {
                        // 加载黑/白过场帧严禁执行海岸转向或累计失海计数，松杆短暂等待加载结束并同步基准时间戳防重复扣减。
                        stop_cruise_timing();
                        stick.release_move();
                        prev_frame = {};
                        const double load_sleep_t0 = ctx.clock->now_s();
                        ctx.clock->sleep_s(0.25);
                        const double load_sleep_t1 = ctx.clock->now_s();
                        no_catch_timer.deduct(std::max(0.0, load_sleep_t1 - load_sleep_t0));
                        prev_tick_t = load_sleep_t1;
                        continue;
                    }
                } else {
                    hud_no_ocean_since = -1.0;
                }
            } else {
                hud_missing_since = -1.0;
                hud_no_ocean_since = -1.0;
            }
        }
        // 首帧若位于内陆（无明显海面）：先做一次快速原地 360° 扫海，避免「人已在海边只是背对大海」却盲目开地图；
        // 仅当四周确认无海时才启用 auto_nav_to_coast 走到海边；一旦抵达海边即停用地图寻路干预。
        if (!startup_coast_checked) {
            startup_coast_checked = true;
            bool confirmed_friend_home_cue =
                cfg.enable_visit_unstuck && has_top_home_return_visual_cue(fv, *ctx.mapper);
            if (confirmed_friend_home_cue && ctx.ocr != nullptr) {
                const Rect home_lbl_roi = detail::map_720(*ctx.mapper, 660.0, 56.0, 140.0, 46.0);
                const auto ocr_hits = ctx.ocr->recognize(fv, home_lbl_roi);
                std::string joined;
                for (const auto& item : ocr_hits) {
                    joined += item.text;
                }
                // 仅当顶部图标下方文字实测含「回家」时才判定为好友星球，避免误点本岛「沐雪季/活动中心」。
                if (joined.find("回家") == std::string::npos) {
                    confirmed_friend_home_cue = false;
                    detail::emit_info(ctx, "顶部金门色块未通过 OCR「回家」复核（识别=" +
                                               (joined.empty() ? std::string("<空>") : joined) +
                                               "），判定为本岛活动图标并跳过误返航");
                }
            }
            if (confirmed_friend_home_cue &&
                !ctx.should_stop() && ctx.clock->now_s() < deadline) {
                const auto vr = try_coastal_visit_reset("开局检测到滞留好友星球，自动返航本岛并固定出港",
                                                        /*reset_no_catch_after=*/false);
                if (vr == CoastalVisitResetOutcome::RecoveredToCoast) {
                    lost_coast_streak = 0;
                    unknown_side_scan_fails = 0;
                    stall_ticks = 0;
                    pier_bypass_cooldown_until = ctx.clock->now_s() + 10.0;
                    prev_frame = {};
                    continue;
                }
                if (vr == CoastalVisitResetOutcome::GoalReached || vr == CoastalVisitResetOutcome::Stopped) {
                    break;
                }
            }
            const bool startup_on_inland_grass_or_snow =
                !scene.on_tidal_flat && scene.tidal_ratio < 0.12 && scene.beach_sand_ratio < 0.18 &&
                scene.raw_deep_ocean_ratio < 0.05 && scene.ocean.ocean_ratio < 0.10 &&
                (scene.inland_grass_ratio >= 0.24 || scene.inland_snow_ratio >= 0.24);
            if (cfg.enable_visit_unstuck && startup_on_inland_grass_or_snow && !ctx.should_stop() &&
                ctx.clock->now_s() < deadline) {
                const auto vr =
                    try_coastal_visit_reset("开局草地/雪地占比超限自动回码头复位", /*reset_no_catch_after=*/false);
                if (vr == CoastalVisitResetOutcome::RecoveredToCoast) {
                    lost_coast_streak = 0;
                    unknown_side_scan_fails = 0;
                    stall_ticks = 0;
                    prev_frame = {};
                    continue;
                }
                if (vr == CoastalVisitResetOutcome::GoalReached || vr == CoastalVisitResetOutcome::Stopped) {
                    break;
                }
            }
            const PierObstacleState startup_pier = analyze_pier_obstacle(scene.pier_mask_small.view());
            detail::emit_info(
                ctx, "开局出生点探针: oc=" + std::to_string(static_cast<int>(scene.ocean.ocean_ratio * 100.0)) +
                         "% deep=" + std::to_string(static_cast<int>(scene.raw_deep_ocean_ratio * 100.0)) +
                         "% sand=" + std::to_string(static_cast<int>(scene.beach_sand_ratio * 100.0)) +
                         "% pier=" + std::to_string(static_cast<int>(scene.pier_ratio * 100.0)) +
                         "% under=" + std::to_string(startup_pier.under_feet_px) +
                         " near=" + std::to_string(startup_pier.near_feet_px) +
                         " grass=" + std::to_string(static_cast<int>(scene.inland_grass_ratio * 100.0)) + "%");
            const bool startup_dock_facing_bridge =
                scene.ocean.ocean_ratio < 0.14 &&
                scene.raw_deep_ocean_ratio < 0.11 &&
                (scene.pier_ratio >= 0.12 || startup_pier.near_feet_px >= 2500 ||
                 startup_pier.under_feet_px >= 1200);
            const bool startup_dock_facing_sea =
                (scene.ocean.ocean_ratio >= 0.14 || scene.raw_deep_ocean_ratio >= 0.11) &&
                (scene.pier_ratio >= 0.16 ||
                 (startup_pier.under_feet_px >= 3500 && startup_pier.near_feet_px >= 7000));
            const bool startup_on_home_dock =
                !startup_on_inland_grass_or_snow &&
                !confirmed_friend_home_cue &&
                (startup_dock_facing_bridge || startup_dock_facing_sea);
            if (startup_on_home_dock && cfg.patrol_minutes >= 0.10 &&
                !ctx.should_stop() && (deadline - ctx.clock->now_s()) >= 12.0) {
                detail::emit_info(ctx, startup_dock_facing_sea && !startup_dock_facing_bridge
                                           ? "开局检测到位于本岛标准大码头出生点（面向大海），先转镜对准角色背后并执行固定出港动作……"
                                           : "开局检测到位于本岛标准大码头出生点（已对准码头桥），执行固定出港动作直抵海岸线……");
                DockExitToCoastConfig dock_cfg{};
                dock_cfg.align_camera_behind_spawn = true;
                dock_cfg.force_turn_180_to_bridge = startup_dock_facing_sea && !startup_dock_facing_bridge;
                const auto dock_res = navigate_out_of_dock_to_coast(ctx, stick, dock_cfg);
                if (ctx.should_stop()) {
                    break;
                }
                if (dock_res.final_side != OceanSide::None) {
                    side = dock_res.final_side;
                    last_known_side = side;
                    coast_patrol_use_map_nav = false;
                    coastal_tracker.reset(side);
                    lost_coast_streak = 0;
                    unknown_side_scan_fails = 0;
                    stall_ticks = 0;
                    pier_bypass_cooldown_until = ctx.clock->now_s() + 10.0;
                    pier_post_uturn_grace_until = ctx.clock->now_s() + 6.0;
                    prev_frame = {};
                    if (nav.active()) nav_trk.reset(ctx.clock->now_s());
                    detail::emit_info(ctx, std::string("本岛码头固定出港完成：海面在") + side_cn(side) +
                                               "，直接进入贴岸巡海");
                    continue;
                }
            }
            double startup_ocean_ratio = ocean.ocean_ratio;
            if (startup_ocean_ratio >= 0.06 && startup_onnx_coast_conflicts_with_land(fv, scene, ctx.mapper)) {
                detail::emit_info(ctx, "开局模型海面与同帧草地证据冲突，不直接锁岸");
                startup_ocean_ratio = 0.0;
            }
            auto scan_startup_coast = [&](bool raised) {
                return scan_360_in_place(ctx, stick, nav, deadline, raised, side, coast_track_offset, seg_ai,
                                         /*require_turn=*/false, /*deep_confirm_min=*/0.025, nullptr,
                                         /*max_sweep_s=*/0.0, /*force_scan_sign=*/0.0, /*startup_land_veto=*/true);
            };
            bool ran_auto_nav = false;
            bool arrived_via_nav = false;
            if (eff_auto_nav_to_coast && startup_ocean_ratio < 0.06 && !ctx.should_stop() &&
                (deadline - ctx.clock->now_s()) >= 20.0) {
                detail::emit_info(ctx, "开局当前朝向未见海面，先快速原地 360°（含平视）扫海确认是否已在海边……");
                if (scan_startup_coast(/*raised=*/false) ||
                    (!ctx.should_stop() && (deadline - ctx.clock->now_s()) >= 12.0 &&
                     scan_startup_coast(/*raised=*/true))) {
                    arrived_via_nav = true;
                    startup_ocean_ratio = 0.12;
                    coast_patrol_use_map_nav = false;
                    coastal_tracker.reset(side);
                    detail::emit_info(ctx, std::string("开局 360° 扫海确认已在海边：海面在") + side_cn(side) +
                                               "，直接开始巡海（不开地图）");
                    prev_frame = {};
                    continue;
                }
            }
            if (!arrived_via_nav && use_map_enabled && eff_auto_nav_to_coast && startup_ocean_ratio < 0.06) {
                const double rem_s = std::max(0.0, deadline - ctx.clock->now_s());
                const double coast_timeout_s = std::min(80.0, std::max(1.5, rem_s * 0.55));
                if (eff_use_cached_map && cfg.patrol_minutes >= 0.10) {
                    (void)ensure_island_map_ready(
                        ctx, nav, "coastal_fishing", nav_opt, /*require_valid_ocean=*/true, &auto_map_init_tried);
                }
                if (nav.active() && cfg.patrol_minutes >= 0.10) {
                    ran_auto_nav = true;
                    detail::emit_info(ctx, "开局未检测到海面，先使用离线地图自动寻路前往海边……");
                    const auto cn = nav.navigate_to_coast(
                        ctx, stick, coast_timeout_s,
                        /*allow_uncached_map_fallback=*/(cfg.patrol_minutes >= 0.50));
                    arrived_via_nav = cn.arrived;
                    detail::emit_info(ctx, cn.arrived ? "已抵达海岸，切回纯视觉+ONNX 巡海算法（停用地图寻路干预）"
                                                      : ("自动前往海边未完全抵达，继续巡海：" + cn.message));
                    (void)lock_top_down_pitch(ctx, stick, 4);
                    last_pitch_t = ctx.clock->now_s();
                    last_map_nav_coast_t = last_pitch_t;
                    prev_frame = {};
                    side = OceanSide::None;
                    nav_trk.reset(ctx.clock->now_s());
                } else if (!nav.active() && cfg.patrol_minutes >= 0.50) {
                    ran_auto_nav = true;
                    detail::emit_info(ctx, "开局未检测到海面且无地图缓存，先按大地图朝向自动前往海边……");
                    const auto cn = nav.navigate_to_coast(
                        ctx, stick, coast_timeout_s, /*allow_uncached_map_fallback=*/true);
                    arrived_via_nav = cn.arrived;
                    detail::emit_info(ctx, cn.arrived ? "已抵达海岸，切回纯视觉+ONNX 巡海算法（停用地图寻路干预）"
                                                      : ("自动前往海边未完全抵达，继续巡海：" + cn.message));
                    (void)lock_top_down_pitch(ctx, stick, 4);
                    last_pitch_t = ctx.clock->now_s();
                    last_map_nav_coast_t = last_pitch_t;
                    prev_frame = {};
                    side = OceanSide::None;
                    nav_trk.reset(ctx.clock->now_s());
                }
                if (ran_auto_nav && !ctx.should_stop() && ctx.clock->now_s() < deadline) {
                    if (auto post_cap = ctx.frames->capture(); post_cap.ok() && !post_cap.value.empty()) {
                        startup_ocean_ratio =
                            segment_coastal_scene(post_cap.value.view(), seg_ai, ctx.mapper, cfg.use_onnx,
                                                  resolve_patrol_beach_seg(ctx, seg_ai, cfg.use_onnx), false)
                                .ocean.ocean_ratio;
                    }
                }
            }
            if (arrived_via_nav || startup_ocean_ratio >= 0.06) {
                if (coast_patrol_use_map_nav && !arrived_via_nav) {
                    detail::emit_info(ctx, "开局已处于海岸视野，使用纯视觉算法巡海（不启用地图寻路干预）");
                }
                coast_patrol_use_map_nav = false;
            }
            const bool skip_short_nav_startup =
                use_map_enabled && nav.active() && eff_auto_nav_to_coast && (cfg.patrol_minutes < 0.10);
            if (!ctx.should_stop() && !skip_short_nav_startup &&
                startup_ocean_ratio < 0.06 && (deadline - ctx.clock->now_s() >= 3.5)) {
                bool locked = false;
                if (ran_auto_nav) {
                    // 地图寻路刚结束且接近海边时，只做一次平视远海确认，不再在内陆做两次 360° 瞎转。
                    detail::emit_info(ctx, "地图寻路后微调平视确认海岸方向……");
                    locked = scan_startup_coast(/*raised=*/true);
                } else {
                    // 真机极性：-dy 抬头望远，+dy 压回俯视。仅非高占比草/雪内陆时先试 1 拍轻抬头确认是否浅滩绿海/低俯角假丢海，
                    // 命中直接跳过 360° 干转；纯草/雪内陆直接走水平 360° 扫海，避免多余俯仰拉镜。
                    bool light_peek_locked = false;
                    petit::coastal::FalseLostSeaRecheckInput startup_recheck_in{};
                    startup_recheck_in.raw_deep_ocean_ratio = scene.raw_deep_ocean_ratio;
                    startup_recheck_in.ocean_ratio = scene.ocean.ocean_ratio;
                    startup_recheck_in.on_tidal_flat = scene.on_tidal_flat;
                    startup_recheck_in.inland_grass_ratio = scene.inland_grass_ratio;
                    startup_recheck_in.inland_snow_ratio = scene.inland_snow_ratio;
                    if (petit::coastal::should_recheck_false_lost_sea(startup_recheck_in) &&
                        !ctx.should_stop() && ctx.clock->now_s() < deadline) {
                        const bool up_ok = stick.drag_camera(0.0, -135.0, 5, 0.014, false);
                        if (up_ok) {
                            ctx.clock->sleep_s(0.12);
                        }
                        if (up_ok && !ctx.should_stop() && ctx.clock->now_s() < deadline) {
                            if (auto peek_cap = ctx.frames->capture(); peek_cap.ok() && !peek_cap.value.empty()) {
                                const ImageView pfv = peek_cap.value.view();
                                const CoastalSceneSegment psc = segment_coastal_scene(
                                    pfv, seg_ai, ctx.mapper, cfg.use_onnx,
                                    resolve_patrol_beach_seg(ctx, seg_ai, cfg.use_onnx), false);
                                petit::coastal::FalseLostSeaRecheckInput recheck_in{};
                                recheck_in.raw_deep_ocean_ratio = psc.raw_deep_ocean_ratio;
                                recheck_in.ocean_ratio = psc.ocean.ocean_ratio;
                                recheck_in.on_tidal_flat = psc.on_tidal_flat;
                                recheck_in.inland_grass_ratio = psc.inland_grass_ratio;
                                recheck_in.inland_snow_ratio = psc.inland_snow_ratio;
                                OceanSide confirmed_side = OceanSide::None;
                                if (!psc.ocean.mask_small.empty()) {
                                    recheck_in.horizon_ocean_ratio =
                                        ahead_horizon_ocean_ratio(psc.ocean.mask_small.view());
                                    confirmed_side = detect_ocean_side(psc.ocean.mask_small.view());
                                    if (confirmed_side == OceanSide::None) {
                                        const CoastlineAnalysis pca = analyze_coastline(
                                            psc.ocean.mask_small.view(), side, coast_track_offset);
                                        recheck_in.horizon_ocean_ratio =
                                            std::max(recheck_in.horizon_ocean_ratio, pca.horizon_ocean_ratio);
                                        recheck_in.ocean_ratio = std::max(recheck_in.ocean_ratio, pca.ocean_ratio);
                                        if (pca.side != OceanSide::None) {
                                            confirmed_side = pca.side;
                                        }
                                    }
                                }
                                if (confirmed_side == OceanSide::None && !psc.raw_deep_mask_small.empty()) {
                                    confirmed_side = detect_ocean_side(psc.raw_deep_mask_small.view());
                                }
                                if (petit::coastal::false_lost_sea_confirmed_sea(recheck_in) &&
                                    confirmed_side != OceanSide::None &&
                                    !startup_onnx_coast_conflicts_with_land(pfv, psc, ctx.mapper)) {
                                    // 受 TopDownPitchGuard 净抬升上限约束回压（单次最多保留 65px 净抬升，后续自动补压回俯视）。
                                    const double return_press =
                                        pitch_guard.compute_return_press_px(135.0, 70.0, ctx.clock->now_s());
                                    (void)stick.drag_camera(0.0, return_press, 4, 0.014, false);
                                    side = confirmed_side;
                                    locked = true;
                                    light_peek_locked = true;
                                    coast_patrol_use_map_nav = false;
                                    coastal_tracker.reset(side);
                                    prev_frame = {};
                                    detail::emit_info(
                                        ctx,
                                        std::string("开局轻抬头确认前方海面（跳过 360° 扫海），海面在") +
                                            side_cn(side) + "，直接切回纯视觉贴岸巡海");
                                } else {
                                    (void)stick.drag_camera(0.0, 135.0, 5, 0.014, false);
                                }
                            } else {
                                (void)stick.drag_camera(0.0, 135.0, 5, 0.014, false);
                            }
                        } else if (up_ok) {
                            (void)stick.drag_camera(0.0, 135.0, 5, 0.014, false);
                        }
                    }
                    if (!light_peek_locked) {
                        detail::emit_info(ctx, "开局视野未见海面，执行原地 360° 扫海定位海岸……");
                        locked = scan_startup_coast(/*raised=*/false);
                        // R69：干沙滩紧邻/背对小码头被挡住视线时，不要原地死转 48s！
                        // 先沿干沙滩（避开草地一侧）走 2.0s 走出码头遮挡（见海即停），再决定是否抬头扫海。
                        if (!locked && !ctx.should_stop() && ctx.clock->now_s() < deadline) {
                            if (auto sand_cap = ctx.frames->capture(); sand_cap.ok() && !sand_cap.value.empty()) {
                                const ImageView sfv = sand_cap.value.view();
                                const CoastalSceneSegment ssc = segment_coastal_scene(
                                    sfv, seg_ai, ctx.mapper, cfg.use_onnx,
                                    resolve_patrol_beach_seg(ctx, seg_ai, cfg.use_onnx), false);
                                const PierObstacleState s_pier = analyze_pier_obstacle(ssc.pier_mask_small.view());
                                if (ssc.beach_sand_ratio >= 0.20 || s_pier.total_px >= 2000) {
                                    detail::emit_info(ctx, "开局位于干沙滩/木码头旁，沿沙滩快走 2.0s 走出遮挡寻海……");
                                    const auto wr = walk_coastal_guarded(
                                        ctx, stick, nav, -VirtualJoystick::kPi * 0.5, 2.0, OceanSide::None,
                                        coast_track_offset, /*stop_on_ocean=*/true, /*stop_on_front_ocean=*/true,
                                        /*stop_on_shore_lane=*/false, /*stop_if_ocean_lost=*/false,
                                        /*min_ocean_ratio=*/0.04, /*step_s=*/0.12, /*stall_confirm_ticks=*/3,
                                        nullptr, /*stop_on_pier=*/false, seg_ai, false, 0.95,
                                        /*stop_on_inland_terrain=*/true, /*blind_bridge_terrain_guard=*/false);
                                    if (wr == GuardWalkStatus::Ocean && !ctx.should_stop()) {
                                        if (auto oc_cap = ctx.frames->capture(); oc_cap.ok() && !oc_cap.value.empty()) {
                                            const CoastalSceneSegment osc = segment_coastal_scene(
                                                oc_cap.value.view(), seg_ai, ctx.mapper, cfg.use_onnx,
                                                resolve_patrol_beach_seg(ctx, seg_ai, cfg.use_onnx), false);
                                            const OceanSide found_s = detect_ocean_side(osc.ocean.mask_small.view());
                                            if (found_s != OceanSide::None) {
                                                side = found_s;
                                                locked = true;
                                            }
                                        }
                                    }
                                    if (!locked && !ctx.should_stop() && ctx.clock->now_s() < deadline) {
                                        locked = scan_startup_coast(/*raised=*/false);
                                    }
                                }
                            }
                        }
                        if (!locked && !ctx.should_stop() && ctx.clock->now_s() < deadline) {
                            detail::emit_info(ctx, "常规视角未见海面，抬头分级 360° 扫海定位远海……");
                            locked = scan_startup_coast(/*raised=*/true);
                        }
                    }
                }
                if (locked) {
                    coast_patrol_use_map_nav = false;
                    coastal_tracker.reset(side);
                    detail::emit_info(ctx, std::string("开局 360° 扫海锁定海岸：海面在") + side_cn(side) +
                                               "，切回纯视觉+ONNX 贴岸巡海");
                } else if ((!cfg.patrol_only || cfg.enable_visit_unstuck) && !ctx.should_stop()) {
                    if (ctx.clock->now_s() >= deadline) {
                        break;
                    }
                    if (try_lost_coast_backoff_rescan(/*startup_land_veto=*/true)) {
                        continue;
                    }
                    // R52：地图寻路或后退重扫后必须抓当前最新帧判定草地/雪地占比，严禁复用寻路前旧帧 scene 导致身处绿草内陆仍漏触 VisitUnstuck。
                    double cur_grass = scene.inland_grass_ratio;
                    double cur_snow = scene.inland_snow_ratio;
                    double cur_tidal = scene.tidal_ratio;
                    double cur_sand = scene.beach_sand_ratio;
                    bool cur_on_tidal = scene.on_tidal_flat;
                    if (auto fresh_cap = ctx.frames->capture(); fresh_cap.ok() && !fresh_cap.value.empty()) {
                        const CoastalSceneSegment fresh_sc = segment_coastal_scene(
                            fresh_cap.value.view(), seg_ai, ctx.mapper, cfg.use_onnx,
                            resolve_patrol_beach_seg(ctx, seg_ai, cfg.use_onnx), false);
                        cur_grass = fresh_sc.inland_grass_ratio;
                        cur_snow = fresh_sc.inland_snow_ratio;
                        cur_tidal = fresh_sc.tidal_ratio;
                        cur_sand = fresh_sc.beach_sand_ratio;
                        cur_on_tidal = fresh_sc.on_tidal_flat;
                    }
                    const bool cur_inland_confirmed =
                        (cur_grass >= 0.24 || cur_snow >= 0.24) &&
                        !cur_on_tidal && cur_tidal < 0.12 && cur_sand < 0.18;
                    if (cur_inland_confirmed) {
                        const auto vr = try_coastal_visit_reset("开局未检测到海岸", /*reset_no_catch_after=*/false);
                        if (vr == CoastalVisitResetOutcome::RecoveredToCoast) {
                            continue;
                        }
                        if (vr == CoastalVisitResetOutcome::GoalReached || vr == CoastalVisitResetOutcome::Stopped) {
                            break;
                        }
                        if (vr == CoastalVisitResetOutcome::RecoveryFailed ||
                            vr == CoastalVisitResetOutcome::CoastNotFoundAfterReset) {
                            safe_stow_rod_for_abort(&fv);
                            res.ok = false;
                            session_interrupted = true;
                            if (vr == CoastalVisitResetOutcome::RecoveryFailed) {
                                res.error_code = "VISIT_RECOVERY_FAILED";
                                res.interrupt_reason = "visit_recovery_failed";
                                res.message = "开局寻岸失败且拜访回家复位未能完成，海岸巡逻安全停止";
                            } else {
                                res.error_code = "COAST_SEARCH_FAILED";
                                res.interrupt_reason = "coast_search_failed";
                                res.message = "开局拜访回家复位后仍未找到海岸，海岸巡逻安全停止";
                            }
                            detail::emit_warn(ctx, res.message);
                            break;
                        }
                    }
                    // 未开启拜访脱卡且仍有充足剩余时长时，记录明确寻岸失败中断归因（#571）。
                    if (cfg.patrol_minutes >= 0.10 && ctx.clock->now_s() < deadline) {
                        safe_stow_rod_for_abort(&fv);
                        res.ok = false;
                        res.error_code = "COAST_SEARCH_FAILED";
                        res.interrupt_reason = "coast_search_failed";
                        res.message = "开局附近未检测到海岸，海岸巡逻安全停止";
                        session_interrupted = true;
                        detail::emit_warn(ctx, res.message);
                        break;
                    }
                }
                prev_frame = {};
                if (nav.active()) nav_trk.reset(ctx.clock->now_s());
                continue;
            }
            if (ran_auto_nav) {
                continue;
            }
        }

        // 近海白浪扩展 + 手机 HUD 遮罩，统一交由 CoastalContourTracker::step_from_scene 零重复 ONNX 推理产出 S3 贴岸决策。
        Image steer_ocean_mask;
        if (ocean.ocean_ratio >= 0.03) {
            steer_ocean_mask = extend_ocean_with_surf(fv, ocean.mask_small.view(), pier_mask.view());
        }
        const ImageView raw_steer_view =
            steer_ocean_mask.empty() ? ocean.mask_small.view() : steer_ocean_mask.view();
        const Image steer_mask_hud =
            petit::coastal::CoastalContourTracker::apply_mobile_hud_mask(raw_steer_view, ctx.mapper);
        const ImageView steer_mask_view = steer_mask_hud.view();

        if (side == OceanSide::None) {
            side = detect_ocean_side(steer_mask_view);
            if (side != OceanSide::None) {
                unknown_side_scan_fails = 0;
                unknown_side_first_lost_t = -1e9;
                last_known_side = side;
                coastal_tracker.reset(side);
                if (coast_patrol_use_map_nav && ocean.ocean_ratio >= 0.06) {
                    coast_patrol_use_map_nav = false;
                }
                detail::emit_info(ctx, std::string("锁定海岸方向：海面在") + side_cn(side));
            } else {
                // 认不出海面方向时绝不能按默认方向继续前进：那等于蒙眼往内陆冲。
                // 先停住按手机窄视角门槛 (0.040) 原地扫海；use_map=true 连续 2 次交由地图返海；
                // use_map=false 连续 >=2 次后执行有界折返探海（最多 2 次），触达上限或超 90s 优雅退出防 >200s 假活空转。
                stick.release_move();
                if (unknown_side_first_lost_t < 0.0) {
                    unknown_side_first_lost_t = now;
                }
                if ((now - last_side_scan_t) >= 6.0) {
                    last_side_scan_t = now;
                    detail::emit_info(ctx, "连续未见海面，原地扫海重新定位海岸……");
                    OceanSide probe_side = side;
                    if (scan_360_in_place(ctx, stick, nav, deadline, /*raised=*/true, probe_side,
                                          coast_track_offset, seg_ai, /*require_turn=*/false,
                                          /*deep_confirm_min=*/0.040, nullptr, /*max_sweep_s=*/12.0)) {
                        side = probe_side;
                        unknown_side_scan_fails = 0;
                        unknown_side_first_lost_t = -1e9;
                        last_known_side = side;
                        coastal_tracker.reset(side);
                        detail::emit_info(ctx, std::string("扫海重新锁定：海面在") + side_cn(side));
                    } else {
                        ++unknown_side_scan_fails;
                        if (unknown_side_scan_fails >= 2 &&
                            run_map_nav_to_coast("连续原地扫海仍未找到海面，启用地图寻路返回海边……",
                                                 /*ignore_cooldown=*/true) != MapCoastNavOutcome::NotRun) {
                            if (side != OceanSide::None || !map_nav_disabled) {
                                continue;
                            }
                            // 地图返海连续失败并已停用本局地图：若有 VisitUnstuck 额度先尝试一次拜访回家复位续钓，
                            // 无额度或未开启时直接安全收竿止损，避免空转多等一轮扫海。
                            if (!cfg.patrol_only && !ctx.should_stop()) {
                                if (ctx.clock->now_s() >= deadline) {
                                    break;
                                }
                                if (try_lost_coast_backoff_rescan()) {
                                    continue;
                                }
                                const auto vr =
                                    (scene.inland_grass_ratio >= 0.24 || scene.inland_snow_ratio >= 0.24)
                                        ? try_coastal_visit_reset("巡逻丢海且扫海与地图返海均失败",
                                                                  /*reset_no_catch_after=*/false)
                                        : CoastalVisitResetOutcome::Unavailable;
                                if (vr == CoastalVisitResetOutcome::RecoveredToCoast) {
                                    continue;
                                }
                                if (vr == CoastalVisitResetOutcome::GoalReached ||
                                    vr == CoastalVisitResetOutcome::Stopped) {
                                    break;
                                }
                                safe_stow_rod_for_abort(&fv);
                                res.ok = false;
                                session_interrupted = true;
                                if (vr == CoastalVisitResetOutcome::RecoveryFailed) {
                                    res.error_code = "VISIT_RECOVERY_FAILED";
                                    res.interrupt_reason = "visit_recovery_failed";
                                    res.message = "巡逻丢海且拜访回家复位失败，海岸巡逻安全停止";
                                } else {
                                    res.error_code = "COAST_SEARCH_FAILED";
                                    res.interrupt_reason = "coast_search_failed";
                                    res.message =
                                        (vr == CoastalVisitResetOutcome::CoastNotFoundAfterReset)
                                            ? "巡逻丢海后拜访回家复位仍未找到海岸，海岸巡逻安全停止"
                                            : (std::string("巡逻丢失海岸且扫海与地图返海均失败，海岸巡逻安全停止") +
                                               (visit_reset_used_since_catch ? "（已复位一次）" : ""));
                                }
                                detail::emit_warn(ctx, res.message);
                                break;
                            }
                            continue;
                        }
                        if (use_map_enabled && map_nav_disabled && unknown_side_scan_fails >= 2 &&
                            !cfg.patrol_only && !ctx.should_stop()) {
                            if (ctx.clock->now_s() >= deadline) {
                                break;
                            }
                            if (try_lost_coast_backoff_rescan()) {
                                continue;
                            }
                            const auto vr =
                                (scene.inland_grass_ratio >= 0.24 || scene.inland_snow_ratio >= 0.24)
                                    ? try_coastal_visit_reset("巡逻丢海且扫海与地图返海均失败",
                                                              /*reset_no_catch_after=*/false)
                                    : CoastalVisitResetOutcome::Unavailable;
                            if (vr == CoastalVisitResetOutcome::RecoveredToCoast) {
                                continue;
                            }
                            if (vr == CoastalVisitResetOutcome::GoalReached ||
                                vr == CoastalVisitResetOutcome::Stopped) {
                                break;
                            }
                            safe_stow_rod_for_abort(&fv);
                            res.ok = false;
                            session_interrupted = true;
                            if (vr == CoastalVisitResetOutcome::RecoveryFailed) {
                                res.error_code = "VISIT_RECOVERY_FAILED";
                                res.interrupt_reason = "visit_recovery_failed";
                                res.message = "巡逻丢海且拜访回家复位失败，海岸巡逻安全停止";
                            } else {
                                res.error_code = "COAST_SEARCH_FAILED";
                                res.interrupt_reason = "coast_search_failed";
                                res.message = std::string("巡逻丢失海岸且扫海与地图返海均失败，海岸巡逻安全停止") +
                                              (visit_reset_used_since_catch ? "（已复位一次）" : "");
                            }
                            detail::emit_warn(ctx, res.message);
                            break;
                        }
                        const double lost_elapsed_s = ctx.clock->now_s() - unknown_side_first_lost_t;
                        if (!use_map_enabled &&
                            (unknown_side_scan_fails >= 4 ||
                             (unknown_side_scan_fails >= 2 && lost_elapsed_s >= 90.0))) {
                            if (try_lost_coast_backoff_rescan()) {
                                continue;
                            }
                            if (!cfg.patrol_only && !ctx.should_stop() && ctx.clock->now_s() < deadline &&
                                (scene.inland_grass_ratio >= 0.24 || scene.inland_snow_ratio >= 0.24)) {
                                const auto vr = try_coastal_visit_reset(
                                    "纯视觉巡逻连续丢海", /*reset_no_catch_after=*/false);
                                if (vr == CoastalVisitResetOutcome::RecoveredToCoast) {
                                    continue;
                                }
                                if (vr == CoastalVisitResetOutcome::GoalReached ||
                                    vr == CoastalVisitResetOutcome::Stopped) {
                                    break;
                                }
                                if (vr == CoastalVisitResetOutcome::RecoveryFailed) {
                                    safe_stow_rod_for_abort(&fv);
                                    res.ok = false;
                                    res.error_code = "VISIT_RECOVERY_FAILED";
                                    res.interrupt_reason = "visit_recovery_failed";
                                    res.message = "纯视觉巡逻丢海且拜访回家复位失败，海岸巡逻安全停止";
                                    session_interrupted = true;
                                    detail::emit_warn(ctx, res.message);
                                    break;
                                }
                            }
                            safe_stow_rod_for_abort(&fv);
                            detail::emit_warn(ctx, "纯海岸视觉模式连续 " +
                                                       std::to_string(unknown_side_scan_fails) +
                                                       " 轮原地扫海与折返探海均未发现海面（失海 " +
                                                       std::to_string(static_cast<int>(std::lround(lost_elapsed_s))) +
                                                       "s），优雅停止巡海防无限空转");
                            res.ok = false;
                            res.error_code = "COAST_LOST_NO_MAP";
                            res.interrupt_reason = "coast_search_failed";
                            res.message = "纯海岸视觉模式连续多轮扫海与折返探海均未发现海面，已安全停止";
                            session_interrupted = true;
                            break;
                        }
                        if (!use_map_enabled && unknown_side_scan_fails >= 2 && !ctx.should_stop()) {
                            const int probe_round = unknown_side_scan_fails - 1; // 1: 180° 折返探海；2: 90° 正交探海
                            const double probe_sign = (last_known_side == OceanSide::Left) ? -1.0 : 1.0;
                            const double probe_yaw_dx = (probe_round == 1) ? (probe_sign * 1600.0) : (probe_sign * 800.0);
                            detail::emit_info(ctx, "纯海岸视觉模式连续扫海未见海面，执行有界折返探海（第 " +
                                                       std::to_string(probe_round) + "/2 次）……");
                            double rem_yaw = probe_yaw_dx;
                            while (std::abs(rem_yaw) >= 12.0 && !ctx.should_stop()) {
                                const double seg = std::clamp(rem_yaw, -215.0, 215.0);
                                if (!stick.drag_camera(seg, 0.0, 4, 0.012, false)) {
                                    break;
                                }
                                nav::record_cam_drag_yaw(nav, seg);
                                rem_yaw -= seg;
                                ctx.clock->sleep_s(0.03);
                            }
                            if (ctx.should_stop()) break;
                            const double probe_walk_s = std::min(2.0, std::max(0.0, deadline - ctx.clock->now_s()));
                            if (probe_walk_s > 0.15) {
                                const auto wr = walk_coastal_guarded(
                                    ctx, stick, nav, -VirtualJoystick::kPi * 0.5, probe_walk_s,
                                    OceanSide::None, coast_track_offset,
                                    /*stop_on_ocean=*/true, /*stop_on_front_ocean=*/true,
                                    /*stop_on_shore_lane=*/false, /*stop_if_ocean_lost=*/false,
                                    0.075, 0.12, 3, nullptr, /*stop_on_pier=*/true, seg_ai,
                                    /*require_deep_ocean_stop=*/true);
                                if (wr == GuardWalkStatus::Stopped) break;
                            }
                            if (auto pc = ctx.frames->capture(); pc.ok() && !pc.value.empty()) {
                                const ImageView pfv = pc.value.view();
                                const CoastalSceneSegment psc =
                                    segment_coastal_scene(pfv, seg_ai, ctx.mapper, cfg.use_onnx, resolve_patrol_beach_seg(ctx, seg_ai, cfg.use_onnx), false);
                                const ImageView p_deep = psc.raw_deep_mask_small.empty()
                                                             ? psc.ocean.mask_small.view()
                                                             : psc.raw_deep_mask_small.view();
                                const Image p_ext = extend_ocean_with_surf(pfv, p_deep, psc.pier_mask_small.view());
                                const Image p_deep_hud =
                                    petit::coastal::CoastalContourTracker::apply_mobile_hud_mask(p_deep, ctx.mapper);
                                const Image p_ext_hud =
                                    petit::coastal::CoastalContourTracker::apply_mobile_hud_mask(p_ext.view(), ctx.mapper);
                                const ScanLockOceanValidity pv = evaluate_scan_lock_ocean_validity(
                                    p_deep_hud.view(), p_ext_hud.view(),
                                    psc.raw_deep_ocean_ratio, psc.ocean.ocean_ratio,
                                    psc.on_tidal_flat, psc.tidal_ratio,
                                    psc.beach_sand_ratio, psc.inland_grass_ratio, psc.inland_snow_ratio,
                                    /*deep_confirm_min=*/0.040, /*allow_seg_ratio_boost=*/true);
                                if (pv.valid && pv.confirmed_side != OceanSide::None) {
                                    side = pv.confirmed_side;
                                    unknown_side_scan_fails = 0;
                                    unknown_side_first_lost_t = -1e9;
                                    last_known_side = side;
                                    coastal_tracker.reset(side);
                                    detail::emit_info(ctx, std::string("折返探海重新锁定海岸：海面在") + side_cn(side));
                                    prev_frame = {};
                                    if (nav.active()) nav_trk.reset(ctx.clock->now_s());
                                    continue;
                                }
                            }
                            last_side_scan_t = ctx.clock->now_s() - 3.0;
                        } else {
                            detail::emit_info(ctx, "扫海仍未找到海面，原地等待下一轮");
                        }
                    }
                }
                prev_frame = {};
                if (nav.active()) nav_trk.reset(ctx.clock->now_s());
                ctx.clock->sleep_s(0.25);
                continue;
            }
        }
        last_known_side = side;
        unknown_side_first_lost_t = -1e9;
        if (coastal_tracker.active_side() != side) {
            coastal_tracker.reset(side);
        }
        petit::coastal::CoastalPatrolContext tracker_ctx{};
        // 复用拍初保存的上一拍步行态（prev_tick_walked 已在拍初清零），确保直道智能疾跑状态机正常推进。
        tracker_ctx.walking = walked_prev_tick;
        tracker_ctx.has_fish_candidate = (!cfg.patrol_only && coastal_fish_confirm_streak > 0);
        tracker_ctx.fish_confirm_streak = coastal_fish_confirm_streak;
        tracker_ctx.pier_seen_ticks = pier_seen_ticks;
        tracker_ctx.stall_ticks = stall_ticks;
        const petit::coastal::CoastalPatrolDecision s3_dec =
            coastal_tracker.step_from_scene(scene, steer_mask_view, tracker_ctx, ctx.mapper);
        const PierObstacleState& pier_state = s3_dec.pier;
        const CoastlineAnalysis& coast = s3_dec.coast;
        // R37：分离纯深海前向走廊占比 (deep_ahead_water_ratio) 与含浅水/浪花的 coast.ahead_corridor_water_ratio，
        // 涉浅水区照常贴深海碰撞体推进，仅纯深海空气墙迎面封路时收敛向海推角。
        double deep_ahead_water_ratio = coast.ahead_corridor_water_ratio;
        if (!scene.raw_deep_mask_small.empty()) {
            const Image deep_mask_hud =
                petit::coastal::CoastalContourTracker::apply_mobile_hud_mask(
                    scene.raw_deep_mask_small.view(), ctx.mapper);
            deep_ahead_water_ratio =
                compute_corridor_water_ratio(deep_mask_hud.view(), 496, 784, 160, 372);
        }
        // R47/R70：纯代码地形门控（海水/浅滩/沙滩/草地(雪地)），不额外调用 ONNX 模型增加资源占用：
        // 只要仍在浅滩 (tidal_ratio>=12%)、沙滩 (beach_sand_ratio>=18%) 或深海/浅水即不触发草地/雪地复位；
        // 严禁单帧暗光绿色海葵浅滩闪断直接触发拜访切星球！必须连续 >=6 帧且失海 >=8.0s 才触发。
        if (scene.ocean.ocean_ratio >= 0.10 || scene.raw_deep_ocean_ratio >= 0.08 ||
            scene.on_tidal_flat || scene.tidal_ratio >= 0.15) {
            last_real_ocean_t = now;
            inland_grass_visit_streak = 0;
        }
        const bool grass_or_snow_over_limit =
            !scene.on_tidal_flat && scene.tidal_ratio < 0.12 && scene.beach_sand_ratio < 0.18 &&
            scene.raw_deep_ocean_ratio < 0.05 && scene.ocean.ocean_ratio < 0.10 &&
            (scene.inland_grass_ratio >= 0.24 || scene.inland_snow_ratio >= 0.24);
        inland_grass_visit_streak = grass_or_snow_over_limit ? (inland_grass_visit_streak + 1) : 0;
        const bool sustained_lost_ocean_for_visit = (last_real_ocean_t < -1e8) || ((now - last_real_ocean_t) >= 8.0);
        if (cfg.enable_visit_unstuck && inland_grass_visit_streak >= 6 && sustained_lost_ocean_for_visit &&
            !ctx.should_stop() && ctx.clock->now_s() < deadline) {
            inland_grass_visit_streak = 0;
            detail::emit_info(
                ctx,
                "[PATROL_EVT] visit_unstuck_fire oc=" +
                    std::to_string(static_cast<int>(std::lround(scene.ocean.ocean_ratio * 100.0))) +
                    "% deep=" + std::to_string(static_cast<int>(std::lround(scene.raw_deep_ocean_ratio * 100.0))) +
                    "% tr=" + std::to_string(static_cast<int>(std::lround(scene.tidal_ratio * 100.0))) +
                    "% sand=" + std::to_string(static_cast<int>(std::lround(scene.beach_sand_ratio * 100.0))) +
                    "% grass=" + std::to_string(static_cast<int>(std::lround(scene.inland_grass_ratio * 100.0))) +
                    "% snow=" + std::to_string(static_cast<int>(std::lround(scene.inland_snow_ratio * 100.0))) + "%");
            const auto vr = try_coastal_visit_reset("草地/雪地占比超限自动回码头复位", /*reset_no_catch_after=*/false);
            if (vr == CoastalVisitResetOutcome::RecoveredToCoast) {
                lost_coast_streak = 0;
                unknown_side_scan_fails = 0;
                stall_ticks = 0;
                prev_frame = {};
                continue;
            }
            if (vr == CoastalVisitResetOutcome::GoalReached || vr == CoastalVisitResetOutcome::Stopped) {
                break;
            }
        }
        if (now - last_hb_t >= 15.0) {
            last_hb_t = now;
            const int hb_oc_pct = static_cast<int>(std::lround(coast.ocean_ratio * 100.0));
            detail::emit_info(ctx, "巡海推进中（" + std::to_string(static_cast<int>(std::lround(now - start_t))) +
                                       "s｜海面在" + side_cn(side) + "｜海面视野占比 " +
                                       std::to_string(hb_oc_pct) + "%）：上鱼 " + std::to_string(res.total_catches) +
                                       " / 抛竿 " + std::to_string(res.casts_attempted) +
                                       " / 鱼影 " + std::to_string(res.fish_sighted) +
                                       " / 掉头 " + std::to_string(res.turnarounds) +
                                       " / 绕障成功 " + std::to_string(res.obstacle_bypasses) +
                                       "（尝试 " + std::to_string(res.obstacle_bypass_attempts) + "）" +
                                       (res.footprints_claimed > 0
                                            ? (" / 足迹 " + std::to_string(res.footprints_claimed))
                                            : std::string()));
        }

        // 0. 仅在尚未抵达海岸、仍处于地图返海过渡态时允许地图区域检查；抵达海边后全程使用纯视觉+ONNX 巡海。
        bool out_of_zone = false;
        if (coast_patrol_use_map_nav && nav.active()) {
            const nav::Pose2D pose = nav.pose();
            out_of_zone = nav.has_zone_constraints("coastal_fishing") &&
                          !nav.is_point_allowed(static_cast<float>(pose.x), static_cast<float>(pose.y), "coastal_fishing");
            if (out_of_zone && !nav_trk.prev_out_of_zone) {
                nav_trk.recovery_cooldown_until = -1e9;
                nav_trk.recovery_stalls = 0;
            }
            nav_trk.prev_out_of_zone = out_of_zone;
            if (out_of_zone && now >= nav_trk.recovery_cooldown_until) {
                did_nav_recovery = true;
                bool arrived = false;
                if (nav::try_nav_shore_recovery(ctx, stick, nav, cap.value, nav_trk.prev_frame, "coastal_fishing",
                                                nav.is_stalled(), lost_coast_streak >= 6,
                                                (lost_coast_streak < 6 && bypass_stage == 0),
                                                nav_trk.recovery_stalls, arrived)) {
                    if (arrived) {
                        lost_coast_streak = 0;
                        bypass_stage = 0;
                        stall_ticks = 0;
                        glide_until = -1e9;
                    }
                    prev_frame = {};
                    nav_trk.reset(ctx.clock->now_s());
                    continue;
                }
                const nav::Pose2D post_p = nav.pose();
                out_of_zone = nav.has_zone_constraints("coastal_fishing") &&
                              !nav.is_point_allowed(static_cast<float>(post_p.x), static_cast<float>(post_p.y), "coastal_fishing");
                if (out_of_zone) nav_trk.recovery_cooldown_until = now + 1.0;
            }
        }

        // 0b. 浅滩滞留守卫前置到鱼影检测之前：防止在 3%~6% 浅滩边缘因反复瞄准失手/取消 `continue` 永远跳过浅滩脱困。
        //
        // 但「深海占比低」不等于「钓不到鱼」：鱼影门控实测 0.6% 深海就能工作，
        // 旧的 0.06 门槛会把整条可钓浅滩判成死水，每 14s 赶一次人，
        // 表现为「明明能沿着浅滩钓，却一直在莫名其妙掉头」。
        if (!cfg.patrol_only) {
            const double dt_shallow = std::clamp(now - last_shallow_eval_t, 0.0, 1.5);
            last_shallow_eval_t = now;
            // 当日间焦散青绿浅海 (scene.ocean.ocean_ratio >= 0.08 且非纯潮滩补洞) 清晰可见时属于正常可钓浅湾，
            // 绝不计入死水浅滩滞留或强行掉头，彻底修复青绿浅滩凸角莫名转头。
            const bool has_fishable_cyan_ocean = (scene.ocean.ocean_ratio >= 0.08 && !scene.used_tidal_fallback);
            const bool shallow_zone =
                !out_of_zone && !has_fishable_cyan_ocean && scene.raw_deep_ocean_ratio < 0.015 &&
                (coast.ocean_ratio >= 0.03 || scene.used_tidal_fallback);
            if (shallow_zone) {
                shallow_patrol_sec += dt_shallow;
                if (res.casts_attempted > shallow_baseline_casts) {
                    shallow_baseline_casts = res.casts_attempted;
                    shallow_patrol_sec = 0.0;
                }
                const double stay_limit = scene.raw_deep_ocean_ratio < 0.005 ? 25.0 : 50.0;
                if (shallow_patrol_sec >= stay_limit && (deadline - ctx.clock->now_s()) >= 6.0) {
                    shallow_patrol_sec = 0.0;
                    low_raw_ocean_ticks = 0;
                    const auto esc_nav = run_map_nav_to_coast(
                        "持续滞留不可钓浅滩区域（纯深海占比偏低），切换地图寻路前往开阔深海海岸……");
                    if (esc_nav != MapCoastNavOutcome::NotRun) {
                        continue;
                    }
                    if (!one_way) {
                        detail::emit_info(ctx, "持续滞留不可钓浅滩且无地图可用，执行 S-curve 掉头驶离浅滩");
                        do_turn_around();
                        prev_frame = {};
                        continue;
                    }
                }
            } else if (has_fishable_cyan_ocean || scene.raw_deep_ocean_ratio >= 0.015) {
                shallow_patrol_sec = 0.0;
                shallow_baseline_casts = res.casts_attempted;
            }
        }

        // 1. 鱼影检测 + 2 帧确认（防浅滩单帧浪花/礁石误报）+ 俯视角估距靠岸 + 瞄准抛竿。
        //    当 coastal_seg.onnx 在宽浅滩触发 Branch 7b 补洞时，鱼影水域门控严格使用纯深海 raw_deep_mask_small，
        //    严禁在不可抛竿的浅滩涉水区把海草/水纹误当鱼影反复抛竿。
        auto fish_ocean_of = [](const CoastalSceneSegment& sc) -> OceanSegmentResult {
            return build_fish_shadow_ocean_mask(sc);
        };
        auto fish_excl_of = [&](const CoastalSceneSegment& sc, const ImageView& frame_ref) -> Image {
            return build_coastal_non_fish_exclusion_mask(sc, frame_ref, ctx.mapper);
        };
        if (!cfg.patrol_only && !out_of_zone &&
            (scene.raw_deep_ocean_ratio >= 0.008 || scene.ocean.ocean_ratio >= 0.06)) {
            const CastStrategyProfile cast_prof = resolve_cast_strategy_profile(cfg.cast_strategy);
            const OceanSegmentResult fish_ocean = fish_ocean_of(scene);
            const Image fish_excl = fish_excl_of(scene, fv);
            auto search_timing = route_metrics.measure(RoutePhase::FishSearch);
            auto infer_timing = route_metrics.measure(RoutePhase::Inference);
            const double fish_det_t0 = ctx.clock->now_s();
            auto fishes = detect_fish_shadows(fv, *ctx.mapper, &fish_ocean,
                                              ctx.fish_detector, cfg.use_onnx,
                                              exclude_xy, cfg.target_quality,
                                              fish_ai, pier_mask.view(), fish_excl.view());
            const double fish_det_s = std::max(0.0, ctx.clock->now_s() - fish_det_t0);
            funnel.record_stage_s(FunnelStage::Recognition, fish_det_s);
            infer_timing.finish();
            search_timing.finish();
            PETIT_IF_DEBUG(const std::size_t dbg_raw_fish_n = fishes.size(););
            const bool has_bobber_tpl = (ctx.vision != nullptr && ctx.vision->bobber.has_templates());
            const double s_cf_pre = std::max(0.25, ctx.mapper->scale());
            const Rect safe_pre = ctx.mapper->safe_rect();
            const double cx_mid_pre = static_cast<double>(safe_pre.x) + static_cast<double>(safe_pre.w) * 0.5;
            // 仅剔除角色脚后跟正后方 (|dx_720|<140 && cy_720>465) 或底边 UI 区 (>555) 的鱼影；
            // 位于左右侧海面 (|dx_720|>=140, cy_720<=555) 的近岸鱼影转屏后即落入正前方抛竿区。
            if (has_bobber_tpl) {
                fishes.erase(std::remove_if(fishes.begin(), fishes.end(), [&](const FishShadow& f) {
                    const double cy_720 = static_cast<double>(f.cy - safe_pre.y) / s_cf_pre;
                    // 以实际安全区中心 cx_mid_pre 折算 720p 横向偏移，避免 20:9 等宽屏以 640 错判中线。
                    const bool side_ocean_fish =
                        std::abs(static_cast<double>(f.cx) - cx_mid_pre) / s_cf_pre >= 140.0;
                    return cy_720 > (side_ocean_fish ? 555.0 : 465.0);
                }), fishes.end());
            }
            bool retrying_route_recast = false;
            if (route_recast.active()) {
                if (route_recast.expired(walk_time_s, now)) {
                    detail::emit_info(ctx, "沿岸小步接近后未能靠近原超距鱼影，结束本次越界补抛追踪");
                    exclude_xy = Point{route_recast.target().cx, route_recast.target().cy};
                    route_recast.reset();
                    coastal_fish_confirm_streak = 0;
                    coastal_fish_confirm_pt.reset();
                    fishes.clear();
                } else {
                    const auto closer = route_recast.observe(
                        fishes, s_cf_pre, walk_time_s,
                        [&](const FishShadow& f) { return estimate_topdown_fish_dist_720(*ctx.mapper, {f.cx, f.cy}); });
                    if (closer.has_value()) {
                        fishes = {*closer};
                        retrying_route_recast = true;
                    } else {
                        fishes.clear();
                    }
                }
            }
            const double cand_dist_pre = fishes.empty()
                ? 0.0
                : estimate_topdown_fish_dist_720(*ctx.mapper, {fishes.front().cx, fishes.front().cy});
            const double cand_cy_720 = fishes.empty()
                ? 0.0
                : (static_cast<double>(fishes.front().cy - safe_pre.y) / s_cf_pre);
            // 正前方过远鱼影或极远侧边鱼影 (>365px) 继续沿海岸靠近后再停步瞄准，避免转屏顶边 y=8 丢鱼 SKIP_LOST。
            const bool fish_still_far_ahead =
                !retrying_route_recast && has_bobber_tpl && !fishes.empty() &&
                ((cand_dist_pre > cast_prof.far_ahead_dist_720 && cand_cy_720 < cast_prof.far_ahead_cy_720) ||
                 (cast_prof.fast_damped_first_jump && cand_dist_pre > 365.0));
            PETIT_IF_DEBUG(
                if (dbg_raw_fish_n > 0) {
                    if (fishes.empty()) {
                        PETIT_DBG_LOG(ctx, "[CAND] raw=" + std::to_string(dbg_raw_fish_n) + " -> all_filtered_behind");
                    } else if (fish_still_far_ahead) {
                        PETIT_DBG_LOG(ctx, "[CAND] raw=" + std::to_string(dbg_raw_fish_n) +
                                               " defer_far_ahead xy=(" + std::to_string(fishes.front().cx) + "," +
                                               std::to_string(fishes.front().cy) + ") dist=" +
                                               std::to_string(static_cast<int>(std::lround(cand_dist_pre))) +
                                               "px cy720=" + std::to_string(static_cast<int>(std::lround(cand_cy_720))) +
                                               " score=" + std::to_string(static_cast<int>(std::lround(fishes.front().score * 100.0))) + "%");
                    }
                }
            );
            if (!fishes.empty() && !fish_still_far_ahead) {
                const FishShadow& cand = fishes.front();
                const double s_cf = s_cf_pre;
                const bool high_conf_instant = (!cand.from_onnx) || (cand.score >= cast_prof.high_conf_instant_score);
                bool confirmed_fish = high_conf_instant;
                if (!confirmed_fish) {
                    if (coastal_fish_confirm_pt.has_value() &&
                        std::hypot(static_cast<double>(cand.cx - coastal_fish_confirm_pt->x),
                                   static_cast<double>(cand.cy - coastal_fish_confirm_pt->y)) <= 160.0 * s_cf) {
                        ++coastal_fish_confirm_streak;
                    } else {
                        coastal_fish_confirm_streak = 1;
                    }
                    coastal_fish_confirm_pt = Point{cand.cx, cand.cy};
                    confirmed_fish = (coastal_fish_confirm_streak >= 2);
                    if (!confirmed_fish) {
                        // P0 必保修复：首帧候选停步前成对释放常驻镜头指与移动指，杜绝 contact 1 残留。
                        stick.release_camera(TouchReleaseReason::Interact);
                        stick.release_move(TouchReleaseReason::Interact);
                        prev_frame = {};
                        ctx.clock->sleep_s(0.08);
                        continue;
                    }
                }
                if (confirmed_fish) {
                    const double coastal_find_s = std::max(0.0, ctx.clock->now_s() - coastal_find_t0);
                    funnel.record_stage_s(FunnelStage::FindFish, coastal_find_s);
                    if (coastal_nav_steps > 0) {
                        funnel.record_stage_s(FunnelStage::PatrolNav, coastal_nav_sum_s);
                    }
                    PETIT_DBG_LOG(ctx, "[TELEM][FIND] algo=coastal find_ms=" +
                                           std::to_string(static_cast<int>(std::lround(coastal_find_s * 1000.0))) +
                                           " nav_ms=" +
                                           std::to_string(static_cast<int>(std::lround(coastal_nav_sum_s * 1000.0))) +
                                           " nav_steps=" + std::to_string(coastal_nav_steps) +
                                           " det_ms=" +
                                           std::to_string(static_cast<int>(std::lround(fish_det_s * 1000.0))) +
                                           " xy=(" + std::to_string(cand.cx) + "," + std::to_string(cand.cy) + ")" +
                                           " score=" + std::to_string(static_cast<int>(std::lround(cand.score * 100.0))) +
                                           "% onnx=" + std::to_string(cand.from_onnx ? 1 : 0) +
                                           " dist=" + std::to_string(static_cast<int>(std::lround(cand_dist_pre))) + "px");
                    coastal_nav_sum_s = 0.0;
                    coastal_nav_steps = 0;
                    PETIT_IF_DEBUG([[maybe_unused]] const double dbg_cycle_t0 = ctx.clock->now_s(););
                    coastal_fish_confirm_streak = 0;
                    coastal_fish_confirm_pt.reset();
                    if (retrying_route_recast) {
                        detail::emit_info(ctx, "沿岸巡逻已靠近原越界鱼影，补抛一次……");
                        route_recast.reset();
                    }
                    res.fish_sighted += static_cast<int>(fishes.size());
                    pier_seen_ticks = 0;
                    // P0 必保修复：确认遇鱼停步掏竿前必须同步释放 contact 1 镜头指与移动指。
                    stick.release_camera(TouchReleaseReason::Interact);
                    stick.release_move(TouchReleaseReason::Interact);
                    if (ctx.hud_probe && !ctx.hud_probe->is_rod_equipped(fv, *ctx.mapper)) {
                        // 二次短确认：避免上鱼动画或按钮淡入单帧抖动误开工具选择轮盘。
                        bool rod_confirmed_missing = true;
                        if (ctx.frames && ctx.clock && !ctx.should_stop()) {
                            ctx.clock->sleep_s(0.22);
                            if (auto rc = ctx.frames->capture(); rc.ok() && !rc.value.empty()) {
                                if (ctx.hud_probe->is_rod_equipped(rc.value.view(), *ctx.mapper)) {
                                    rod_confirmed_missing = false;
                                }
                            }
                        }
                        if (rod_confirmed_missing) {
                            // 先排查是否因上一次抛竿未收线导致右侧工具栏隐藏，再补掏钓竿。
                            if (retract_if_line_still_active(ctx, fv, 0.12)) {
                                prev_frame = {};
                                nav_trk.reset(ctx.clock->now_s());
                                continue;
                            }
                            if ((ctx.clock->now_s() - last_rod_equip_t) < 15.0) {
                                // 仅在上一次掏竿失败后的 15s 冷却期内跳过，严禁空手落入抛竿流程。
                                exclude_xy = Point{cand.cx, cand.cy};
                                prev_frame = {};
                                nav_trk.reset(ctx.clock->now_s());
                                continue;
                            }
                            detail::ensure_rod_equipped(ctx, fv);
                            bool equipped_ok = false;
                            if (ctx.frames && !ctx.should_stop()) {
                                if (auto eq = ctx.frames->capture(); eq.ok() && !eq.value.empty()) {
                                    equipped_ok = ctx.hud_probe->is_rod_equipped(eq.value.view(), *ctx.mapper);
                                }
                            }
                            if (!equipped_ok) {
                                ++rod_equip_fail_streak;
                                if (rod_equip_fail_streak >= 2) {
                                    detail::emit_warn(ctx, "连续 2 次掏竿未生效，疑似残留界面/拍照态遮挡，执行通用界面恢复……");
                                    (void)recover_from_accidental_dialogue(
                                        ctx, &stick, 8.0, /*relock_pitch_after=*/true);
                                    rod_equip_fail_streak = 0;
                                    last_rod_equip_t = -1e9;
                                } else {
                                    last_rod_equip_t = ctx.clock->now_s();
                                }
                                prev_frame = {};
                                nav_trk.reset(ctx.clock->now_s());
                                continue;
                            }
                            rod_equip_fail_streak = 0;
                            last_rod_equip_t = -1e9;
                        }
                    } else {
                        rod_equip_fail_streak = 0;
                    }
                    if (nav.active()) nav.publish_state("fishing", std::nullopt, {}, false);
                    // R35：钓鱼前锁定巡逻海侧方向，钓完强制按原锁定方向快速复位，绝不瞎猜往左还是往右走。
                    const OceanSide pre_fish_locked_side =
                        (side != OceanSide::None) ? side : last_known_side;
                    FishShadow target = cand;
                    // 09-L: 单帧作用域像素摘要缓存（消除裸指针地址复用悬垂隐患）并严格透传 cfg.use_onnx。
                    CoastalSceneSegment shared_scene = scene;
                    bool shared_scene_computed = false;
                    std::uint64_t shared_scene_hash = 0u;
                    int shared_scene_w = 0;
                    int shared_scene_h = 0;
                    auto get_scene_for = [&](const ImageView& rf) -> const CoastalSceneSegment& {
                        const std::uint64_t frame_hash = detail::compute_frame_scene_cache_hash(rf);
                        if (!shared_scene_computed || frame_hash != shared_scene_hash ||
                            rf.width() != shared_scene_w || rf.height() != shared_scene_h) {
                            shared_scene = segment_coastal_scene(
                                rf, seg_ai, ctx.mapper, cfg.use_onnx,
                                resolve_patrol_beach_seg(ctx, seg_ai, cfg.use_onnx), false);
                            shared_scene_computed = true;
                            shared_scene_hash = frame_hash;
                            shared_scene_w = rf.width();
                            shared_scene_h = rf.height();
                        }
                        return shared_scene;
                    };
                    auto reacquire_fn = [&](const ImageView& rf) {
                        const CoastalSceneSegment& rsc = get_scene_for(rf);
                        const OceanSegmentResult rfo = fish_ocean_of(rsc);
                        const Image rexcl = fish_excl_of(rsc, rf);
                        return detect_fish_shadows(rf, *ctx.mapper, &rfo,
                                                   ctx.fish_detector, cfg.use_onnx,
                                                   std::nullopt, cfg.target_quality,
                                                   fish_ai, rsc.pier_mask_small.view(), rexcl.view());
                    };
                    // 按所选抛竿策略执行对心转屏与靠岸走近，钓完原路回正。
                    double pre_aim_cam_dx = 0.0;
                    double pre_aim_body_heading_deg = 0.0;
                    bool has_pre_aim_body_heading = false;
                    const auto nav_dpp = nav.calibrated_deg_per_camera_px();
                    double aligned_deg = 9999.0;
                    center_camera_on_fish(ctx, stick, target, reacquire_fn, pre_aim_cam_dx,
                                          cast_prof.cam_max_total_dx, cast_prof.cam_max_iters, cfg.cast_strategy,
                                          nav_dpp, &aligned_deg);
                    if (aligned_deg < 9000.0) {
                        pre_aim_body_heading_deg = aligned_deg;
                        has_pre_aim_body_heading = true;
                    }
                    auto coast_water_mask_fn = [&](const ImageView& rf) -> Image {
                        const CoastalSceneSegment& rsc = get_scene_for(rf);
                        return (rsc.used_tidal_fallback && !rsc.raw_deep_mask_small.empty())
                                   ? rsc.raw_deep_mask_small
                                   : rsc.ocean.mask_small;
                    };
                    const double kApproachTriggerDist720 = cast_prof.approach_trigger_dist_720;
                    const double kApproachIdealDist720 = cast_prof.approach_ideal_dist_720;
                    const double kRejectDist720 = cast_prof.reject_dist_720;
                    const ApproachFishResult ap = has_bobber_tpl
                        ? approach_fish_in_topdown_view(
                              ctx, stick, target, reacquire_fn, coast_water_mask_fn,
                              /*trigger_dist_720=*/kApproachTriggerDist720,
                              /*ideal_dist_720=*/kApproachIdealDist720,
                              /*max_steps=*/3, &pre_aim_cam_dx)
                        : ApproachFishResult{};
                    if (cast_prof.recenter_after_approach && ap.reacquired && !ctx.should_stop()) {
                        const double post_dx_720 = (static_cast<double>(target.cx) - cx_mid_pre) / s_cf_pre;
                        if (std::abs(post_dx_720) > cast_prof.recenter_post_dx_thresh) {
                            double re_aligned_deg = 9999.0;
                            center_camera_on_fish(ctx, stick, target, reacquire_fn, pre_aim_cam_dx,
                                                  cast_prof.recenter_max_total_dx, cast_prof.recenter_max_iters,
                                                  cfg.cast_strategy, nav_dpp, &re_aligned_deg);
                            if (re_aligned_deg < 9000.0) {
                                pre_aim_body_heading_deg = re_aligned_deg;
                                has_pre_aim_body_heading = true;
                            }
                        }
                    }
                    if (coast_patrol_use_map_nav && std::abs(pre_aim_cam_dx) >= 1.0) {
                        nav::record_cam_drag_yaw(nav, pre_aim_cam_dx);
                    }
                    const int est_dist_720 = static_cast<int>(std::lround(
                        estimate_topdown_fish_dist_720(*ctx.mapper, {target.cx, target.cy})));
                    const double final_dx_720 = std::abs(static_cast<double>(target.cx) - cx_mid_pre) / s_cf_pre;
                    const double final_dy_up_720 = (static_cast<double>(safe_pre.y) + 420.0 * s_cf_pre - static_cast<double>(target.cy)) / s_cf_pre;
                    // 高置信 ONNX 鱼影在俯视角靠岸走近 1..2 步后若仅被浅水浪花瞬时遮挡 1 步 (!ap.reacquired && ap.lost_steps <= 1)，
                    // 只要几何投影估距已落入 95..325px 舒适射程，直接切入抛竿瞄准镜由 strict_hit 二次复核；
                    // 若连续 >=2 步追近均未再见鱼影 (lost_steps >= 2)，说明鱼已游离/出画，直接跳过避免对空水盲瞄。
                    const bool allow_projected_aim_verify =
                        (!ap.reacquired && ap.lost_steps <= 1 && has_bobber_tpl && cand.from_onnx && cand.score >= 0.45 &&
                         ap.steps_taken >= 1 && est_dist_720 >= 95 && est_dist_720 <= 325 &&
                         final_dx_720 <= 165.0 && final_dy_up_720 >= -10.0);
                    if (!ap.reacquired && !allow_projected_aim_verify) {
                        PETIT_IF_DEBUG(
                            ++dbg_fish_skipped_lost;
                            dbg_total_fish_s += (ctx.clock->now_s() - dbg_cycle_t0);
                            PETIT_DBG_LOG(ctx, "[CYCLE] SKIP_LOST ms=" +
                                                   std::to_string(static_cast<int>(std::lround((ctx.clock->now_s() - dbg_cycle_t0) * 1000.0))) +
                                                   " steps=" + std::to_string(ap.steps_taken) +
                                                   " est_dist=" + std::to_string(est_dist_720) +
                                                   " skip_lost_tot=" + std::to_string(dbg_fish_skipped_lost));
                        );
                        detail::emit_info(ctx, "沿鱼影方向跟进寻觅后未再发现鱼影，恢复原方向继续巡海");
                        if (!ctx.should_stop() && std::abs(pre_aim_cam_dx) >= 15.0) {
                            (void)stick.drag_camera(-pre_aim_cam_dx, 0.0, 5, 0.018, /*resume_move=*/false);
                            if (coast_patrol_use_map_nav) nav::record_cam_drag_yaw(nav, -pre_aim_cam_dx);
                        }
                        last_hb_t = ctx.clock->now_s();
                        place_history.clear();
                        place_warned = false;
                        stall_grace_until = last_hb_t + 2.2;
                        prev_frame = {};
                        if (nav.active()) nav_trk.reset(ctx.clock->now_s());
                        continue;
                    }
                    const bool reject_by_sector =
                        cast_prof.strict_sector_gate && (final_dx_720 > 190.0 || final_dy_up_720 < -15.0);
                    if (ctx.vision && ctx.vision->bobber.has_templates() &&
                        (est_dist_720 > kRejectDist720 || reject_by_sector)) {
                        PETIT_IF_DEBUG(
                            ++dbg_fish_skipped_sector;
                            dbg_total_fish_s += (ctx.clock->now_s() - dbg_cycle_t0);
                            PETIT_DBG_LOG(ctx, "[CYCLE] SKIP_SECTOR ms=" +
                                                   std::to_string(static_cast<int>(std::lround((ctx.clock->now_s() - dbg_cycle_t0) * 1000.0))) +
                                                   " est_dist=" + std::to_string(est_dist_720) +
                                                   " dx=" + std::to_string(static_cast<int>(std::lround(final_dx_720))) +
                                                   " dy_up=" + std::to_string(static_cast<int>(std::lround(final_dy_up_720))) +
                                                   " skip_sec_tot=" + std::to_string(dbg_fish_skipped_sector));
                        );
                        detail::emit_info(ctx, reject_by_sector
                                                   ? ("鱼影仍过于偏侧（横向偏移 " +
                                                      std::to_string(static_cast<int>(std::lround(final_dx_720))) +
                                                      "px 超出抛竿扇区），跳过并继续沿海岸巡海")
                                                   : (ap.hit_waterline
                                                          ? ("俯视估距 " + std::to_string(est_dist_720) +
                                                             "px 已抵水岸仍超抛竿门限（" +
                                                             std::to_string(static_cast<int>(kRejectDist720)) +
                                                             "px），跳过继续巡海")
                                                          : ("靠岸后俯视估距 " + std::to_string(est_dist_720) +
                                                             "px 仍超抛竿门限，恢复原方向继续巡海")));
                        exclude_xy = Point{target.cx, target.cy};
                        if (!ctx.should_stop() && std::abs(pre_aim_cam_dx) >= 15.0) {
                            (void)stick.drag_camera(-pre_aim_cam_dx, 0.0, 5, 0.018, /*resume_move=*/false);
                            if (coast_patrol_use_map_nav) nav::record_cam_drag_yaw(nav, -pre_aim_cam_dx);
                        }
                        last_hb_t = ctx.clock->now_s();
                        place_history.clear();
                        place_warned = false;
                        stall_grace_until = last_hb_t + 2.2;
                        prev_frame = {};
                        if (nav.active()) nav_trk.reset(ctx.clock->now_s());
                        continue;
                    }
                    // 镜头与角色已静止：直接复用靠岸末帧已算好的 shared_scene，零冗余 coastal_seg.onnx 推理。
                    CoastalSceneSegment cached_scene = shared_scene;
                    auto refresh_cached_scene = [&]() {
                        if (ctx.frames && !ctx.should_stop()) {
                            if (auto sc_cap = ctx.frames->capture(); sc_cap.ok() && !sc_cap.value.empty()) {
                                cached_scene = segment_coastal_scene(
                                    sc_cap.value.view(), seg_ai, ctx.mapper, cfg.use_onnx,
                                    resolve_patrol_beach_seg(ctx, seg_ai, cfg.use_onnx), false);
                            }
                        }
                    };
                    if (!shared_scene_computed) {
                        refresh_cached_scene();
                    }
                    auto aim_detect_fn = [&](const ImageView& rf) {
                        const OceanSegmentResult cfo = fish_ocean_of(cached_scene);
                        const Image cexcl = fish_excl_of(cached_scene, rf);
                        return detect_fish_shadows(rf, *ctx.mapper, &cfo,
                                                   ctx.fish_detector, cfg.use_onnx,
                                                   std::nullopt, cfg.target_quality,
                                                   fish_ai, cached_scene.pier_mask_small.view(), cexcl.view());
                    };
                    detail::emit_info(ctx, "发现 " + std::to_string(fishes.size()) + " 条海鱼影，俯视估距 " +
                                               std::to_string(est_dist_720) + "px，停步瞄准鱼身 (" +
                                               std::to_string(target.cx) + "," + std::to_string(target.cy) + ")……");
                    // 每条鱼影落盘一张带元数据的截图：抛竿转化率、距离分布、周旋耗时
                    // 这些只能从真机画面反推，光看计数日志调不动参数。
                    {
                        JsonValue fm = JsonValue::object();
                        fm.set("fish_count", static_cast<int>(fishes.size()));
                        fm.set("est_dist_720", est_dist_720);
                        fm.set("target_cx", target.cx);
                        fm.set("target_cy", target.cy);
                        fm.set("ocean_ratio", coast.ocean_ratio);
                        fm.set("raw_deep_ratio", scene.raw_deep_ocean_ratio);
                        fm.set("side", std::string(side == OceanSide::Left ? "left" : (side == OceanSide::Right ? "right" : "none")));
                        detail::emit_shot(ctx, "fish", "approach", "fish_approach", &fm);
                    }
                    const double cam_before_attempt = pre_aim_cam_dx;
                    PatrolFishingConfig eff_fish_cfg = cfg;
                    if (cast_prof.cap_coastal_onnx_bite_timeout && scene.from_onnx) {
                        eff_fish_cfg.bite_timeout_s = std::min(cfg.bite_timeout_s, 9.8);
                    }
                    const double coastal_cycle_t0 = ctx.clock->now_s();
                    const int casts_before = res.casts_attempted;
                    const int escaped_before = session_stats.escaped;
                    const int bite_to_before = session_stats.bite_timeouts;
                    const int reel_to_before = session_stats.reel_timeouts;
                    const auto f_res = attempt_fish_with_stamina_retry(
                        ctx, stick, eff_fish_cfg, illum, res, last_call_check_t, target,
                        /*strict_hit=*/(ctx.vision && ctx.vision->bobber.has_templates()),
                        /*cancel_down=*/false, side, reacquire_fn,
                        /*guard_competitor=*/false, {}, deadline, &pre_aim_cam_dx,
                        aim_detect_fn, refresh_cached_scene, coast_water_mask_fn, &session_stats,
                        has_pre_aim_body_heading ? std::optional<double>(pre_aim_body_heading_deg) : std::nullopt);
                    const int delta_casts = std::max(0, res.casts_attempted - casts_before);
                    for (int dc = 0; dc < delta_casts; ++dc) funnel.record_cast();
                    if (f_res == FishAttemptResult::Caught) {
                        funnel.record_catch();
                    } else if (f_res == FishAttemptResult::CastRejected) {
                        funnel.record_verify_reject();
                    } else if (f_res == FishAttemptResult::Missed || f_res == FishAttemptResult::OutOfRange) {
                        // 断线脱钩与收线超时均属咬钩后脱钩（hooked_lost），仅等咬超时计为空竿（empty_cast）。
                        const int d_hooked_lost = std::max(0, session_stats.escaped - escaped_before) +
                                                  std::max(0, session_stats.reel_timeouts - reel_to_before);
                        const int d_bite_to = std::max(0, session_stats.bite_timeouts - bite_to_before);
                        if (d_hooked_lost > 0 || d_bite_to > 0) {
                            for (int i = 0; i < d_hooked_lost; ++i) funnel.record_hooked_lost();
                            for (int i = 0; i < d_bite_to; ++i) funnel.record_empty_cast();
                        } else if (delta_casts > 0) {
                            funnel.record_hooked_lost();
                        } else {
                            funnel.record_aim_cancel();
                        }
                    }
                    const double coastal_cycle_s = std::max(0.0, ctx.clock->now_s() - coastal_cycle_t0);
                    funnel.record_stage_s(FunnelStage::Cycle, coastal_cycle_s);
                    PETIT_DBG_LOG(ctx, "[TELEM][CYCLE] algo=coastal outcome=" +
                                           std::string(f_res == FishAttemptResult::Caught ? "caught"
                                                       : (f_res == FishAttemptResult::CastRejected ? "rejected" : "miss")) +
                                           " total_ms=" +
                                           std::to_string(static_cast<int>(std::lround(coastal_cycle_s * 1000.0))) +
                                           " casts=" + std::to_string(delta_casts));
                    coastal_find_t0 = ctx.clock->now_s();
                    if (funnel.should_emit_periodic(10)) {
                        funnel.mark_periodic_emitted();
                        detail::emit_info(ctx, funnel.format_periodic_cn(ctx.clock->now_s() - start_t));
                    }
                    if (coast_patrol_use_map_nav && std::abs(pre_aim_cam_dx - cam_before_attempt) >= 1.0) {
                        nav::record_cam_drag_yaw(nav, pre_aim_cam_dx - cam_before_attempt);
                    }
                    if (f_res == FishAttemptResult::StaminaStop) {
                        if (cfg.auto_resupply_food && resupplies_done < cfg.max_resupplies &&
                            !ctx.should_stop()) {
                            stick.release_all();
                            detail::emit_info(
                                ctx, "抛竿中体力耗尽，触发自动体力食物补给（第 " +
                                         std::to_string(resupplies_done + 1) + "/" +
                                         std::to_string(cfg.max_resupplies) + " 次）");
                            StaminaResupplyConfig rcfg{};
                            rcfg.recipe = cfg.resupply_recipe;
                            rcfg.shop_loops = cfg.resupply_shop_loops;
                            rcfg.max_quality = cfg.resupply_max_quality;
                            rcfg.quick_eat_after = true;
                            rcfg.return_to_coast = true;
                            auto pause = route_metrics.pause_scope();
                            const auto resupply_res = run_stamina_resupply(ctx, rcfg);
                            pause.resume();
                            no_catch_timer.sync_external_paused_total(route_metrics.paused_s());
                            if (resupply_res.ok && resupply_res.ate_food &&
                                resupply_res.returned_to_coast && !ctx.should_stop()) {
                                ++resupplies_done;
                                detail::emit_info(
                                    ctx, "自动体力食物补给完成（烹饪 " +
                                             std::to_string(resupply_res.cooked_rounds) +
                                             " 轮），恢复海岸巡海");
                                hud_missing_since = -1.0;
                                hud_no_ocean_since = -1.0;
                                prev_frame = {};
                                if (nav.active()) nav_trk.reset(ctx.clock->now_s());
                                continue;
                            }
                            detail::emit_warn(
                                ctx, "自动体力食物补给未完成（" + resupply_res.stop_reason +
                                         "）：" + resupply_res.message);
                        }
                        res.interrupt_reason = "stamina_empty";
                        res.message = (cfg.auto_resupply_food && resupplies_done >= cfg.max_resupplies)
                                          ? ("抛竿中体力耗尽且自动补给已达上限（" +
                                             std::to_string(cfg.max_resupplies) +
                                             " 次），停止海岸巡海")
                                          : "抛竿中体力耗尽且无法自动补食，停止海岸巡海";
                        session_interrupted = true;
                        detail::emit_warn(ctx, res.message);
                        break;
                    }
                    if (f_res == FishAttemptResult::Aborted) {
                        if (!ctx.should_stop()) {
                            if (auto ac = ctx.frames->capture(); ac.ok() && !ac.value.empty()) {
                                const auto nr =
                                    net_guard.check_and_recover(ctx, ac.value.view(), &stick, false);
                                if (nr.recovered()) {
                                    no_catch_timer.sync_external_paused_total(route_metrics.paused_s());
                                    hud_missing_since = -1.0;
                                    hud_no_ocean_since = -1.0;
                                    (void)lock_top_down_pitch(ctx, stick, 4);
                                    last_pitch_t = ctx.clock->now_s();
                                    prev_frame = {};
                                    if (nav.active()) nav_trk.reset(last_pitch_t);
                                    continue;
                                }
                                if (!nr.ok_to_continue()) {
                                    res.ok = false;
                                    res.error_code = nr.error_code;
                                    if (nr.is_fatal()) {
                                        network_fatal_triggered = true;
                                        res.interrupt_reason = "network_fatal";
                                    }
                                    res.message = nr.error_code.empty()
                                                      ? nr.message
                                                      : ("[" + nr.error_code + "] " + nr.message);
                                }
                            }
                        }
                        if (!res.ok || (!ctx.should_stop() && ctx.clock->now_s() < deadline)) {
                            session_interrupted = true;
                        }
                        break;
                    }
                    if (f_res == FishAttemptResult::Caught) {
                        // 仅真正成功钓获上鱼才重置有效无鱼获计时器并恢复本段 VisitUnstuck 复位额度。
                        no_catch_timer.sync_external_paused_total(route_metrics.paused_s());
                        no_catch_timer.reset(ctx.clock->now_s());
                        no_catch_alert.sync_paused_total(route_metrics.paused_s());
                        no_catch_alert.on_catch(ctx, ctx.clock->now_s());
                        visit_reset_used_since_catch = false;
                        exclude_xy.reset();
                        route_recast.reset();
                        shallow_reject_streak = 0;
                        shallow_patrol_sec = 0.0;
                        if (coast_patrol_use_map_nav && nav.active()) nav.notify_event_completed();
                    } else if (f_res == FishAttemptResult::OutOfRange && !retrying_route_recast) {
                        // #603 首次超距取消不立即拉黑原鱼影，沿当前海岸巡逻路线小步接近后补抛 1 次。
                        exclude_xy.reset();
                        route_recast.arm(cand, cand_dist_pre, walk_time_s, ctx.clock->now_s());
                        shallow_reject_streak = 0;
                        detail::emit_info(ctx, "抛竿超距限位，继续沿海岸小步接近原鱼影后补抛一次");
                    } else if (f_res == FishAttemptResult::CastRejected) {
                        exclude_xy = Point{target.cx, target.cy};
                        route_recast.reset();
                        ++shallow_reject_streak;
                    } else {
                        exclude_xy = Point{target.cx, target.cy};
                        route_recast.reset();
                        shallow_reject_streak = 0;
                    }
                    if (!ctx.should_stop()) {
                        bool post_idle_ok = false;
                        if (cast_prof.stow_rod_after_coastal_attempt) {
                            // v034_classic / center_recheck / flick_cast：钓后主动收竿回空手并清零掏竿冷却，
                            // 避免举竿限制移动并确保 15s 内遇到下一条鱼可立即重掏。
                            if (ctx.frames != nullptr && ctx.hud_probe != nullptr && ctx.mapper != nullptr) {
                                auto post = ctx.frames->capture();
                                if (post.ok() && !post.value.empty()) {
                                    post_idle_ok = ctx.hud_probe->is_idle_hud(post.value.view(), *ctx.mapper);
                                    if (!post_idle_ok) {
                                        (void)retract_if_line_still_active(ctx, post.value.view(), 0.12);
                                    }
                                    auto after = ctx.frames->capture();
                                    const ImageView rv = (after.ok() && !after.value.empty())
                                                             ? after.value.view()
                                                             : post.value.view();
                                    if (!detail::stow_rod_if_equipped(ctx, rv)) {
                                        detail::emit_warn(ctx, "抛竿后未能确认收起钓竿，移动可能受限");
                                    } else {
                                        last_rod_equip_t = -1e9;
                                        if (f_res != FishAttemptResult::Caught) {
                                            detail::emit_info(ctx, "已收起钓竿与浮标，恢复空手巡海");
                                        }
                                    }
                                }
                            }
                            if (std::abs(pre_aim_cam_dx) >= 15.0) {
                                (void)stick.drag_camera(-pre_aim_cam_dx, 0.0, 6, 0.025, /*resume_move=*/false);
                                if (coast_patrol_use_map_nav) nav::record_cam_drag_yaw(nav, -pre_aim_cam_dx);
                            }
                            (void)recover_from_accidental_dialogue(ctx, &stick, 6.0, /*relock_pitch_after=*/false);
                            (void)lock_top_down_pitch(ctx, stick, cast_prof.post_cast_pitch_passes);
                        } else {
                            // 保持持竿巡海：只要确认当前手持钓竿/空闲 HUD，绝不再打开工具栏收竿；仅在鱼线未收回时兜底收线。
                            if (ctx.frames != nullptr && ctx.hud_probe != nullptr && ctx.mapper != nullptr) {
                                auto post = ctx.frames->capture();
                                if (post.ok() && !post.value.empty()) {
                                    Image latest_post = std::move(post.value);
                                    post_idle_ok = ctx.hud_probe->is_idle_hud(latest_post.view(), *ctx.mapper);
                                    if (!post_idle_ok) {
                                        const int wait_iters = (f_res == FishAttemptResult::Caught) ? 3 : 2;
                                        for (int w = 0; w < wait_iters && !post_idle_ok && !ctx.should_stop(); ++w) {
                                            ctx.clock->sleep_s(0.18);
                                            if (auto wcap = ctx.frames->capture(); wcap.ok() && !wcap.value.empty()) {
                                                latest_post = std::move(wcap.value);
                                                post_idle_ok = ctx.hud_probe->is_idle_hud(latest_post.view(), *ctx.mapper);
                                            }
                                        }
                                    }
                                    if (!post_idle_ok) {
                                        (void)retract_if_line_still_active(ctx, latest_post.view(), 0.12);
                                        if (auto after = ctx.frames->capture(); after.ok() && !after.value.empty()) {
                                            post_idle_ok = ctx.hud_probe->is_idle_hud(after.value.view(), *ctx.mapper);
                                        }
                                    }
                                }
                            }
                            if (std::abs(pre_aim_cam_dx) >= 15.0) {
                                const int restore_steps = cast_prof.fast_damped_first_jump ? 4 : 5;
                                const double restore_step_s = cast_prof.fast_damped_first_jump ? 0.014 : 0.020;
                                (void)stick.drag_camera(-pre_aim_cam_dx, 0.0, restore_steps, restore_step_s, /*resume_move=*/false);
                                if (coast_patrol_use_map_nav) nav::record_cam_drag_yaw(nav, -pre_aim_cam_dx);
                            }
                            if (!post_idle_ok) {
                                (void)recover_from_accidental_dialogue(ctx, &stick, 6.0, /*relock_pitch_after=*/false);
                            }
                            (void)lock_top_down_pitch(
                                ctx, stick,
                                (f_res == FishAttemptResult::Caught && post_idle_ok)
                                    ? 1
                                    : std::clamp(cast_prof.post_cast_pitch_passes, 1, 4));
                        }
                        pure_yaw_pd.reset();
                        last_pure_yaw_t = -1e9;
                        last_pitch_t = ctx.clock->now_s();
                        PETIT_IF_DEBUG(
                            const double dbg_now_end = ctx.clock->now_s();
                            const double dbg_cycle_s = dbg_now_end - dbg_cycle_t0;
                            dbg_total_fish_s += dbg_cycle_s;
                            const double dbg_sess_s = std::max(1.0, dbg_now_end - start_t);
                            const int dbg_rate_fph = static_cast<int>(std::lround(res.total_catches * 3600.0 / dbg_sess_s));
                            PETIT_DBG_LOG(ctx, "[CYCLE] res=" + std::to_string(static_cast<int>(f_res)) +
                                                   " cycle_ms=" + std::to_string(static_cast<int>(std::lround(dbg_cycle_s * 1000.0))) +
                                                   " | catches=" + std::to_string(res.total_catches) +
                                                   "/" + std::to_string(res.casts_attempted) +
                                                   " sighted=" + std::to_string(res.fish_sighted) +
                                                   " skip(lost=" + std::to_string(dbg_fish_skipped_lost) +
                                                   ",sec=" + std::to_string(dbg_fish_skipped_sector) +
                                                   ") sess_s=" + std::to_string(static_cast<int>(std::lround(dbg_sess_s))) +
                                                   " fish_s=" + std::to_string(static_cast<int>(std::lround(dbg_total_fish_s))) +
                                                   " cruise_s=" + std::to_string(static_cast<int>(std::lround(std::max(0.0, dbg_sess_s - dbg_total_fish_s)))) +
                                                   " => rate=" + std::to_string(dbg_rate_fph) + " 条/h");
                        );
                        // 成功收竿回到主界面后交由 FootprintsScheduler 按用户细分化策略评估是否顺手领奖。
                        if (f_res == FishAttemptResult::Caught && cfg.effective_auto_claim_footprints() &&
                            !ctx.should_stop() && ctx.clock->now_s() < deadline &&
                            (eff_max_catches <= 0 || res.total_catches < eff_max_catches)) {
                            if (auto fc = ctx.frames->capture(); fc.ok() && !fc.value.empty()) {
                                const auto fp_r = detail::maybe_claim_hud_footprints_scheduled(
                                    ctx, fc.value.view(), fp_state, FootprintsBoundaryKind::AfterCatch);
                                res.footprints_claimed = fp_state.total_claimed;
                                if (fp_r.triggered && !ctx.should_stop()) {
                                    if (fp_r.returned_to_hud) {
                                        (void)lock_top_down_pitch(ctx, stick, 4);
                                        last_pitch_t = ctx.clock->now_s();
                                    } else {
                                        res.message = "钓获后足迹领奖未能确认返回主世界 HUD，安全停止巡海";
                                        session_interrupted = true;
                                        detail::emit_warn(ctx, res.message);
                                        break;
                                    }
                                }
                            }
                        }
                        if (f_res != FishAttemptResult::Caught && !ctx.should_stop()) {
                            const auto nc_rc = check_no_catch_timeout(nullptr);
                            if (nc_rc == NoCatchCheckOutcome::StopGoal || nc_rc == NoCatchCheckOutcome::StopAbort) {
                                break;
                            }
                            if (nc_rc == NoCatchCheckOutcome::Recovered) {
                                continue;
                            }
                        }
                    }
                    if (shallow_reject_streak >= 2 && !ctx.should_stop() && ctx.clock->now_s() < deadline) {
                        shallow_reject_streak = 0;
                        shallow_patrol_sec = 0.0;
                        const auto esc_nav = run_map_nav_to_coast(
                            "浅滩区域连续无法抛竿（红圈/离水面近一点），切换地图寻路前往深海海岸……",
                            /*ignore_cooldown=*/true);
                        if (esc_nav == MapCoastNavOutcome::NotRun || esc_nav == MapCoastNavOutcome::RanNotArrived) {
                            if (one_way) {
                                res.message = "单程浅滩区域持续无法抛竿结束";
                                break;
                            }
                            detail::emit_info(ctx, "浅滩连续拒抛且无地图直达，执行 S-curve 掉头驶离浅滩区");
                            do_turn_around();
                        }
                        prev_frame = {};
                        continue;
                    }
                    // 钓获/收竿刚回到主界面时，先彻底释放镜头指与左摇杆并等待主世界 HUD 淡入稳态后再校准圆心，
                    // 防止首次 walk_forward 的 ACTION_DOWN 被渔获横幅淡出动画吞掉造成后续只发 ACTION_MOVE 断触。
                    stick.release_camera(TouchReleaseReason::Interact);
                    stick.release_move(TouchReleaseReason::Interact);
                    if (ctx.frames && ctx.clock && !ctx.should_stop()) {
                        for (int h_try = 0; h_try < 3 && !ctx.should_stop(); ++h_try) {
                            auto hc = ctx.frames->capture();
                            if (hc.ok() && !hc.value.empty()) {
                                const bool idle_ok =
                                    (ctx.hud_probe == nullptr) || ctx.hud_probe->is_idle_hud(hc.value.view(), *ctx.mapper);
                                if (idle_ok) {
                                    (void)stick.calibrate_from_frame(hc.value.view());
                                    break;
                                }
                            }
                            ctx.clock->sleep_s(0.10);
                        }
                        // R35：钓完方向快速锁定复位——严格以钓鱼前锁定的 pre_fish_locked_side 为准，
                        // 若此时正对大海或海偏到反侧，1~2 步单向转镜把海放回原锁定侧，彻底杜绝钓完不知道往左还是往右走。
                        if (pre_fish_locked_side != OceanSide::None && !ctx.should_stop()) {
                            for (int r_try = 0; r_try < 2 && !ctx.should_stop(); ++r_try) {
                                auto rc = ctx.frames->capture();
                                if (!rc.ok() || rc.value.empty()) break;
                                const CoastalSceneSegment rsc = segment_coastal_scene(
                                    rc.value.view(), seg_ai, ctx.mapper, cfg.use_onnx,
                                    resolve_patrol_beach_seg(ctx, seg_ai, cfg.use_onnx), false);
                                Image rsurf;
                                if (rsc.ocean.ocean_ratio >= 0.025) {
                                    rsurf = extend_ocean_with_surf(
                                        rc.value.view(), rsc.ocean.mask_small.view(), rsc.pier_mask_small.view());
                                }
                                const ImageView rmask_raw =
                                    rsurf.empty() ? rsc.ocean.mask_small.view() : rsurf.view();
                                const Image rmask_hud =
                                    petit::coastal::CoastalContourTracker::apply_mobile_hud_mask(rmask_raw, ctx.mapper);
                                const OceanSide cur_s = detect_ocean_side(rmask_hud.view());
                                const auto rca = analyze_coastline(rmask_hud.view(), pre_fish_locked_side, coast_track_offset);
                                const bool facing_sea = (rca.ahead_corridor_water_ratio >= 0.35);
                                const bool wrong_side = (cur_s != OceanSide::None && cur_s != pre_fish_locked_side);
                                const bool sea_missing = (rsc.ocean.ocean_ratio < 0.06 && rsc.raw_deep_ocean_ratio < 0.04);
                                if (!facing_sea && !wrong_side && !sea_missing) {
                                    break;
                                }
                                double reset_dx = 0.0;
                                if (sea_missing) {
                                    reset_dx = (pre_fish_locked_side == OceanSide::Left) ? -260.0 : 260.0;
                                } else {
                                    // 原海在左(Left)而当前正对海/海在右：向右转(+dx)把海放回左侧；原海在右同理向左转(-dx)。
                                    const double step_px = wrong_side ? 360.0 : 240.0;
                                    reset_dx = (pre_fish_locked_side == OceanSide::Left) ? step_px : -step_px;
                                }
                                if (stick.drag_camera(reset_dx, 0.0, 5, 0.014, /*resume_move=*/false)) {
                                    if (nav.active()) nav::record_cam_drag_yaw(nav, reset_dx);
                                    ctx.clock->sleep_s(0.05);
                                } else {
                                    break;
                                }
                            }
                            side = pre_fish_locked_side;
                            last_known_side = pre_fish_locked_side;
                            coastal_tracker.reset(pre_fish_locked_side);
                            smoothed_bearing_deg.reset();
                            cruise_yaw_ctrl.reset();
                        }
                    }
                    last_hb_t = ctx.clock->now_s();
                    place_history.clear();
                    place_warned = false;
                    joy_zero_shift_ticks = 0;
                    joy_reseated_since_move = false;
                    stall_grace_until = last_hb_t + 2.2;
                    prev_frame = {};
                    if (nav.active()) nav_trk.reset(ctx.clock->now_s());
                    continue;
                }
            } else {
                coastal_fish_confirm_streak = 0;
                coastal_fish_confirm_pt.reset();
            }
        } else {
            coastal_fish_confirm_streak = 0;
            coastal_fish_confirm_pt.reset();
        }

        // 2. 跳跃提示即时响应（仅开启自动跳跃开关时生效）。
        if (cfg.auto_jump && JumpPromptDetector::is_visible(fv, *ctx.mapper)) {
            (void)stick.tap_slot("jump_button", 0.04);
        }

        // 2b. 木码头禁区主动斜前绕障与浅水安全移交：
        // - 步行态保持连续 2 帧去抖（近脚/脚底 >=2.5k、脚底触板 >0 或前方 >=48k 立即触发并硬穿透绕桥冷却）；
        // - 疾跑态（含点按后 2.0s 黄光未亮前加速盲窗）移速约步行 2x，收紧单帧触发门槛至
        //   detected || ahead>=24k || (side_front>=14k && ahead>=6k)（L/R 严格对称，并防端点边角 ahead=0..1k 空触发）；
        // - 前方初露端倪 (total>=12k || ahead>=12k || side_front>=8k) 时同步输出预警，主巡海即刻禁向海斜切并减速退跑。
        const bool frame_sprint_ring_lit =
            cfg.effective_continuous_sprint() && stick.is_multitouch() &&
            ctx.mapper != nullptr && detect_is_sprinting(fv, *ctx.mapper);
        const bool move_outer_held_for_pier =
            stick.is_move_outer_ring_held(kSprintMinOuterRatio);
        const bool vis_sprinting_now_pier =
            frame_sprint_ring_lit && move_outer_held_for_pier;
        const bool recent_sprint_tap_for_pier =
            (sprint_state.fired_in_current_hold && move_outer_held_for_pier) ||
            (sprint_state.last_sprint_tap_s > -1e8 && (now - sprint_state.last_sprint_tap_s) <= 2.0);
        const bool sprint_active_for_pier =
            cfg.effective_continuous_sprint() &&
            (vis_sprinting_now_pier || sprint_state.last_visual_sprinting || recent_sprint_tap_for_pier);
        const int eff_feet_px = std::max(pier_state.near_feet_px, pier_state.under_feet_px);
        const bool pier_y_near = (pier_state.pier_bottom_y_720.value_or(0.0) >= 240.0);
        // R57/R60：浅滩保护与木码头触发门限均受热更新 PierBypassTuningConfig 控制。
        const bool on_coral_tidal_flat = (scene.on_tidal_flat || scene.tidal_ratio >= pier_tuning.tidal_ratio_guard);
        const bool feet_on_real_pier =
            stick.is_multitouch()
                ? (on_coral_tidal_flat
                       ? ((eff_feet_px >= pier_tuning.tidal_feet_min_px) ||
                          (eff_feet_px >= 4000 && pier_state.ahead_px >= pier_tuning.tidal_ahead_min_px + 2000))
                       : ((pier_state.under_feet_px >= pier_tuning.under_feet_min_px) ||
                          (eff_feet_px >= pier_tuning.eff_feet_min_px &&
                           (pier_state.ahead_px >= pier_tuning.eff_feet_front_min_px ||
                            pier_state.side_front_px >= pier_tuning.eff_feet_front_min_px)) ||
                          (eff_feet_px >= 2000 &&
                           (pier_state.ahead_px >= std::max(6000, pier_tuning.ahead_min_px - 4000) ||
                            pier_state.side_front_px >= std::max(14000, pier_tuning.ahead_min_px - 6000)))))
                : ((eff_feet_px >= 10000) ||
                   (eff_feet_px >= 1500 &&
                    (pier_state.ahead_px >= 8000 || pier_state.side_front_px >= 7000)));
        const bool pier_early_warning =
            (!on_coral_tidal_flat && pier_y_near &&
             ((pier_state.ahead_px >= std::max(8000, pier_tuning.ahead_min_px - 4000)) ||
              (pier_state.side_front_px >= 8500 && pier_state.ahead_px >= 5000))) ||
            feet_on_real_pier;
        const bool pier_sprint_urgent =
            stick.is_multitouch()
                ? (sprint_active_for_pier &&
                   (feet_on_real_pier ||
                    (on_coral_tidal_flat
                         ? (pier_state.ahead_px >= pier_tuning.tidal_ahead_min_px + 2000)
                         : (pier_y_near &&
                            (pier_state.ahead_px >= pier_tuning.ahead_min_px ||
                             (pier_state.total_px >= pier_tuning.total_min_px &&
                              pier_state.ahead_px >= pier_tuning.total_ahead_min_px))))))
                : (sprint_active_for_pier &&
                   (pier_state.detected || pier_state.ahead_px >= 11000 ||
                    (pier_state.side_front_px >= 7000 && pier_state.ahead_px >= 3000) ||
                    feet_on_real_pier));
        if (pier_state.under_feet_px > 0) {
            ++pier_under_feet_streak;
        } else {
            pier_under_feet_streak = 0;
        }
        // R31/R38：绕桥失败或贴海掉头后的脱离保护期内，严禁因脚下仍沾原码头边缘 (ahead_px 仅 3k~7k、已背对码头)
        // 立即二次穿透冷却导致原地往返掉头重新扎回码头；仅当正前方也确实被木板重度阻挡 (ahead_px>=24k) 且脚底连续踩板 (>=6k)
        // 时才允许在保护期内穿透；常规冷却期保持原有保护策略。
        const bool in_post_uturn_pier_grace = (now < pier_post_uturn_grace_until);
        const bool pier_cooldown_penetrate =
            in_post_uturn_pier_grace
                ? (pier_under_feet_streak >= 2 && pier_state.under_feet_px >= 6000 &&
                   pier_state.ahead_px >= 24000)
                : ((pier_state.ahead_px >= pier_tuning.tidal_ahead_min_px) ||
                   (pier_cooldown_from_failure && feet_on_real_pier) ||
                   (!on_coral_tidal_flat && pier_under_feet_streak >= 2 &&
                    (pier_state.under_feet_px >= pier_tuning.under_feet_min_px ||
                     (pier_state.under_feet_px >= 2000 &&
                      pier_state.ahead_px >= std::max(6000, pier_tuning.ahead_min_px - 4000)))));
        // R59/R60：移动端非浅滩木码头触发门限受 PierBypassTuningConfig 热更新控制。
        const bool pier_signal_valid =
            stick.is_multitouch()
                ? (feet_on_real_pier ||
                   (on_coral_tidal_flat
                        ? (pier_state.ahead_px >= pier_tuning.tidal_ahead_min_px)
                        : (pier_y_near &&
                           ((pier_state.ahead_px >= pier_tuning.ahead_min_px) ||
                            (pier_state.total_px >= pier_tuning.total_min_px &&
                             pier_state.ahead_px >= pier_tuning.total_ahead_min_px)))))
                : (feet_on_real_pier ||
                   (pier_state.ahead_px >= 8500) ||
                   (pier_state.side_front_px >= 7000 && pier_state.ahead_px >= 3000) ||
                   (pier_state.total_px >= 14000 && pier_state.ahead_px >= 4000));
        // R69：巨石/岩崖否决木桥误报（coastal_seg_int8.onnx 会把海滩尽头棕色巨石误吐出 24k~32k pier 像素）：
        // 检测时传空 pier_mask，避免被误报的木桥掩膜把真实巨石挖空；命中巨石墙时严禁进入木桥绕行，直接原地 180° 掉头！
        const bool pier_candidate_raw =
            pier_signal_valid &&
            (s3_dec.pier_in_no_go_zone || pier_state.detected || pier_sprint_urgent || pier_cooldown_penetrate) &&
            side != OceanSide::None;
        bool pier_vetoed_by_boulder = false;
        if (pier_candidate_raw && !feet_on_real_pier && pier_state.under_feet_px < 4000 &&
            pier_state.ahead_px < 38000) {
            // R72：传入真实 pier_mask_small，避免夜晚冷蓝灰小码头木板被 b3d 误判成 171k 巨石反杀木桥绕行；
            // 真巨石外围未被 pier_mask 覆盖的岩体及 has_ahead_boulder_wall 仍可正常否决假木桥。
            const Close3DBoulderHit b3d_veto =
                detect_close_3d_boulder_block(fv, steer_mask_view, scene.pier_mask_small.view());
            const bool wall_veto = has_ahead_boulder_wall(fv, steer_mask_view);
            if (b3d_veto.detected || wall_veto) {
                pier_vetoed_by_boulder = true;
                pier_seen_ticks = 0;
                if (now >= stall_grace_until && (now - last_turn_t) >= 3.5) {
                    if (one_way) {
                        res.message = "单程到达巨石崖壁尽头";
                        break;
                    }
                    stick.release_camera(TouchReleaseReason::SharpTurn);
                    stick.release_move(TouchReleaseReason::SharpTurn);
                    sync_sprint_rearm_on_stick_drop();
                    nav_trk.flush_yaw();
                    stop_cruise_timing();
                    detail::emit_info(ctx, "检测到前方巨石/岩崖（否决木桥误报，ahead=" +
                                               std::to_string(pier_state.ahead_px / 1000) +
                                               "k），停脚原地直接 180° 转视角掉头……");
                    (void)do_turn_around();
                    prev_frame = {};
                    continue;
                }
            }
        }
        if (pier_candidate_raw && !pier_vetoed_by_boulder &&
            (now >= pier_bypass_cooldown_until || pier_cooldown_penetrate)) {
            const bool urgent_pier =
                feet_on_real_pier ||
                (pier_state.ahead_px >= 20000) ||
                pier_sprint_urgent;
            pier_seen_ticks = urgent_pier ? std::max(2, pier_seen_ticks + 1) : (pier_seen_ticks + 1);
            if (pier_seen_ticks >= 2) {
                pier_seen_ticks = 0;
                pier_under_feet_streak = 0;
                stick.release_camera(TouchReleaseReason::Interact);
                stick.release_move(TouchReleaseReason::Interact);
                sync_sprint_rearm_on_stick_drop();
                nav_trk.flush_yaw();
                stop_cruise_timing();
                const coastal::LargeDockScanSample cur_dock_sample{
                    .ocean_ratio = scene.ocean.ocean_ratio,
                    .raw_deep_ocean_ratio = scene.raw_deep_ocean_ratio,
                    .inland_grass_ratio = scene.inland_grass_ratio,
                    .inland_snow_ratio = scene.inland_snow_ratio,
                    .under_feet_px = pier_state.under_feet_px,
                    .near_feet_px = pier_state.near_feet_px,
                    .ahead_px = pier_state.ahead_px,
                    .total_px = pier_state.total_px,
                    .in_no_go_zone = pier_state.in_no_go_zone,
                };
                // R86：只有脚下真踩上宽大木甲板 (under_feet_px >= kLargeDockEnterUnderFeetPx) 才触发大码头脱困；
                // 若人仍在沙滩/浅水旁擦过码头边（under_feet_px 很低但 near_feet/total 高），禁止误判大码头受困触发传送回家，
                // 直接落入正常绕码头逻辑从陆侧一次性优雅绕过。
                if (pier_state.under_feet_px >= coastal::kLargeDockEnterUnderFeetPx &&
                    coastal::is_trapped_on_large_dock(cur_dock_sample)) {
                    ++res.obstacle_bypass_attempts;
                    const auto large_dock_rc =
                        try_escape_large_harbor_dock(/*startup_land_veto=*/false, /*require_dock_confirm=*/false);
                    if (large_dock_rc == coastal::LargeDockEscapeStatus::Stopped) {
                        break;
                    }
                    if (large_dock_rc == coastal::LargeDockEscapeStatus::Escaped) {
                        ++res.obstacle_bypasses;
                        continue;
                    }
                    // R49 大码头固定脱困衔接：滑墙/扫陆未能一次离甲板时，禁止依赖 try_escape_trapped_on_dock 累满 2 次
                    // 导致重入大码头脱困空转，直接触发拜访回家固定出港（回本岛固定刷点 + 固定步长离港上岸）。
                    if (cfg.enable_visit_unstuck) {
                        const auto v_out = try_coastal_visit_reset(
                            "大码头受困回本岛固定出港", /*reset_no_catch_after=*/false);
                        if (v_out == CoastalVisitResetOutcome::RecoveredToCoast) {
                            pier_bypass_cooldown_until = ctx.clock->now_s() + 10.0;
                            pier_cooldown_from_failure = false;
                            prev_frame = {};
                            ++res.obstacle_bypasses;
                            continue;
                        }
                        if (v_out == CoastalVisitResetOutcome::Stopped ||
                            v_out == CoastalVisitResetOutcome::GoalReached) {
                            break;
                        }
                        if (v_out == CoastalVisitResetOutcome::RecoveryFailed) {
                            res.ok = false;
                            session_interrupted = true;
                            res.error_code = "VISIT_RECOVERY_FAILED";
                            res.interrupt_reason = "visit_recovery_failed";
                            res.message = "大码头受困且拜访回家复位未能完成，海岸巡逻安全停止";
                            detail::emit_warn(ctx, res.message);
                            break;
                        }
                    }
                    const int trap_rc = try_escape_trapped_on_dock();
                    if (trap_rc == 1) continue;
                    if (trap_rc == 2) break;
                    // 仍身处宽大木甲板内部时严禁落入小码头斜退绕桥（小桥逻辑在 60k 宽甲板上无效且空耗 30s），
                    // 直接进入下一轮大码头脱困或重扫。
                    continue;
                }
                if (stick.is_multitouch()) {
                    // R53/R55：45s 内连续 3 次撞击码头/栈桥死角，立即升级触发拜访回家固定出港，避免夹角空耗；
                    // 正常遇桥时优先调用 bypass_pier_obstacle 从陆侧（左/右）一次性绕过木桥继续巡航，
                    // 仅当陆侧确实被草坡/崖壁/宽大码头封死无法绕过时，才退回固定后退+180°掉头兜底。
                    const double dock_hit_now = ctx.clock->now_s();
                    if (dock_hit_now - small_dock_window_start_t > 45.0) {
                        small_dock_hit_count = 0;
                        small_dock_window_start_t = dock_hit_now;
                    }
                    ++small_dock_hit_count;
                    if (cfg.enable_visit_unstuck && small_dock_hit_count >= 3) {
                        small_dock_hit_count = 0;
                        detail::emit_warn(ctx, "45s 内连续 3 次撞击码头/栈桥死角，触发拜访回家固定出港脱困……");
                        const auto v_out = try_coastal_visit_reset(
                            "连续撞击码头死角回本岛固定出港", /*reset_no_catch_after=*/false);
                        if (v_out == CoastalVisitResetOutcome::RecoveredToCoast) {
                            pier_bypass_cooldown_until = ctx.clock->now_s() + 10.0;
                            pier_cooldown_from_failure = false;
                            prev_frame = {};
                            ++res.obstacle_bypasses;
                            continue;
                        }
                        if (v_out == CoastalVisitResetOutcome::Stopped ||
                            v_out == CoastalVisitResetOutcome::GoalReached) {
                            break;
                        }
                        if (v_out == CoastalVisitResetOutcome::RecoveryFailed) {
                            res.ok = false;
                            session_interrupted = true;
                            res.error_code = "VISIT_RECOVERY_FAILED";
                            res.interrupt_reason = "visit_recovery_failed";
                            res.message = "连续撞击码头死角且拜访回家复位未能完成，海岸巡逻安全停止";
                            detail::emit_warn(ctx, res.message);
                            break;
                        }
                    }
                    const char* bypass_dir_cn = (side == OceanSide::Left) ? "右侧(陆侧)" : "左侧(陆侧)";
                    detail::emit_info(ctx, std::string("检测到前方木桥/码头（前方 ") +
                                               std::to_string(pier_state.ahead_px / 1000) + "k，脚下 " +
                                               std::to_string(eff_feet_px / 1000) + "k），优先尝试从" +
                                               bypass_dir_cn + "一次性绕过……");
                    ++res.obstacle_bypass_attempts;
                    bool pier_hit_inland_boundary = false;
                    const bool bypassed = bypass_pier_obstacle(
                        ctx, stick, nav, side, coast_track_offset, deadline, eff_feet_px, seg_ai,
                        cfg.effective_continuous_sprint(), &pier_hit_inland_boundary, &shot_throttle, &pier_tuning);
                    if (ctx.should_stop()) break;
                    if (bypassed) {
                        small_dock_hit_count = 0;
                        dock_trap_failures.reset();
                        ++res.obstacle_bypasses;
                        pier_bypass_cooldown_until = ctx.clock->now_s() + 14.0;
                        pier_cooldown_from_failure = false;
                        post_pier_return_until = ctx.clock->now_s() + 10.0;
                        if (auto post_cap = ctx.frames->capture(); post_cap.ok() && !post_cap.value.empty()) {
                            const CoastalSceneSegment post_sc = segment_coastal_scene(
                                post_cap.value.view(), seg_ai, ctx.mapper, cfg.use_onnx,
                                resolve_patrol_beach_seg(ctx, seg_ai, cfg.use_onnx), false);
                            if (post_sc.raw_deep_ocean_ratio < 0.05) {
                                return_seaward_after_bypass(ctx, stick, nav, side, coast_track_offset, 2.2, seg_ai,
                                                            0.0, /*stop_on_pier=*/true);
                            }
                        }
                        if (use_contour_2d) {
                            contour_bump_boost_until = ctx.clock->now_s() + 3.5;
                        }
                        detail::emit_info(ctx, std::string("已从") + bypass_dir_cn + "一次性绕过木桥/码头，继续沿海岸巡航");
                        stall_ticks = 0;
                        boulder_streak = 0;
                        lost_coast_streak = 0;
                        pier_seen_ticks = 0;
                        pier_bypass_fail_streak = 0;
                        glide_until = -1e9;
                        prev_ahead_x.reset();
                        prev_frame = {};
                        nav_trk.reset(ctx.clock->now_s());
                        continue;
                    }
                    // R77/r110：正常遇木桥绕行受阻时允许同向短退微调再绕一次；
                    // 但若陆侧已直接撞到内陆草地/雪地边界（pier_hit_inland_boundary，典型为沙滩尽头褐岩崖壁贴草坪），
                    // 说明陆侧彻底封死无路可绕，直接执行 180° 掉头并清零 small_dock_hit_count，
                    // 避免在崖壁尽头反复重试 3 次误触发 60s 拜访回家复位。
                    if ((ctx.clock->now_s() - last_pier_bypass_fail_t) > 35.0) {
                        pier_bypass_fail_streak = 0;
                    }
                    ++pier_bypass_fail_streak;
                    last_pier_bypass_fail_t = ctx.clock->now_s();
                    if (!pier_hit_inland_boundary && pier_bypass_fail_streak < 2 && side != OceanSide::None &&
                        !ctx.should_stop() &&
                        ctx.clock->now_s() < deadline) {
                        detail::emit_info(ctx, "木码头绕行受阻（不执行错误掉头），先沿后内陆斜退脱离夹角再同向绕过……");
                        const double esc_back_in = (side == OceanSide::Left)
                                                       ? (VirtualJoystick::kPi * 0.25)
                                                       : (VirtualJoystick::kPi * 0.75);
                        const double esc_inland = (side == OceanSide::Left) ? 0.0 : VirtualJoystick::kPi;
                        const double esc_fwd_in = (side == OceanSide::Left)
                                                      ? (-VirtualJoystick::kPi * 0.25)
                                                      : (-VirtualJoystick::kPi * 0.75);
                        const auto eb = walk_coastal_guarded(ctx, stick, nav, esc_back_in, 0.85, side, coast_track_offset,
                                                   false, false, false, false, 0.0, 0.10, 3, nullptr,
                                                   false, seg_ai, false, 0.90, true, false);
                        if (eb != GuardWalkStatus::OceanLost &&
                            !ctx.should_stop() && ctx.clock->now_s() < deadline) {
                            (void)walk_coastal_guarded(ctx, stick, nav, esc_inland, 0.65, side, coast_track_offset,
                                                       false, false, false, false, 0.0, 0.10, 3, nullptr,
                                                       false, seg_ai, false, 0.90, true, false);
                        }
                        if (!ctx.should_stop() && ctx.clock->now_s() < deadline) {
                            (void)walk_coastal_guarded(ctx, stick, nav, esc_fwd_in, 0.80, side, coast_track_offset,
                                                       false, true, false, false, 0.0, 0.10, 3, nullptr,
                                                       true, seg_ai, false, 0.92, true, false);
                        }
                        prev_frame = {};
                        nav_trk.reset(ctx.clock->now_s());
                        continue;
                    }
                    detail::emit_info(ctx, "陆侧绕桥受阻（" +
                                               std::string(pier_hit_inland_boundary ? "触及草/雪边界" : "通道连续受阻") +
                                               "），先向海侧退回沙滩再执行 180° 掉头……");
                    pier_bypass_fail_streak = 0;
                    small_dock_hit_count = 0;
                    // r111：若绕桥时已踩上草/雪边界（典型为崖壁尽头贴草坪），先沿后海侧退回沙滩见到海面再掉头，
                    // 防止在草坪上原地 180° 掉头后 oc=0%/grass=50% 误触发 70s 拜访回家复位。
                    if (pier_hit_inland_boundary && side != OceanSide::None &&
                        !ctx.should_stop() && ctx.clock->now_s() < deadline) {
                        const double sea_back_rad = (side == OceanSide::Left)
                                                        ? (VirtualJoystick::kPi * 0.80)
                                                        : (VirtualJoystick::kPi * 0.20);
                        (void)walk_coastal_guarded(ctx, stick, nav, sea_back_rad, 1.25,
                                                   OceanSide::None, coast_track_offset,
                                                   /*stop_on_ocean=*/true, /*stop_on_front_ocean=*/true,
                                                   /*stop_on_shore_lane=*/false, /*stop_if_ocean_lost=*/false,
                                                   0.06, 0.12, 3, nullptr, /*stop_on_pier=*/false, seg_ai,
                                                   /*require_deep_ocean_stop=*/true);
                    }
                    stick.release_move(TouchReleaseReason::SharpTurn);
                    stick.release_camera(TouchReleaseReason::SharpTurn);
                    if (ctx.should_stop()) break;
                    if (one_way) {
                        res.message = "单程遇木码头结束";
                        break;
                    }
                    const OceanSide pre_dock_side = side;
                    bool turned_ok = do_turn_around();
                    if (!turned_ok && !ctx.should_stop() && ctx.clock->now_s() < deadline &&
                        pre_dock_side != OceanSide::None) {
                        const double rem_dir = (pre_dock_side == OceanSide::Left) ? -1.0 : 1.0;
                        const double step_px = std::clamp(pier_tuning.uturn_fallback_yaw_px / 4.0, 150.0, 220.0);
                        detail::emit_info(ctx, "原地补齐 180° 转向以彻底背离码头……");
                        for (int si = 0; si < 4 && !ctx.should_stop(); ++si) {
                            (void)stick.drag_camera(rem_dir * step_px, 0.0, 5, 0.012, false);
                            ctx.clock->sleep_s(0.05);
                        }
                        side = (pre_dock_side == OceanSide::Left) ? OceanSide::Right : OceanSide::Left;
                        last_known_side = side;
                        turned_ok = true;
                    }
                    if (turned_ok && !ctx.should_stop() && ctx.clock->now_s() < deadline) {
                        (void)walk_coastal_guarded(ctx, stick, nav, -VirtualJoystick::kPi * 0.5, 0.55, side,
                                                   coast_track_offset, false, false, false, false, 0.0, 0.12, 3,
                                                   nullptr, /*stop_on_pier=*/true, seg_ai, false, 0.85,
                                                   /*stop_on_inland_terrain=*/true,
                                                   /*blind_bridge_terrain_guard=*/true);
                    }
                    const double post_turn_now = ctx.clock->now_s();
                    pier_bypass_cooldown_until = post_turn_now + (turned_ok ? 5.0 : 1.5);
                    pier_post_uturn_grace_until = turned_ok ? (post_turn_now + 3.0) : -1e9;
                    pier_cooldown_from_failure = !turned_ok;
                    stall_ticks = 0;
                    pier_seen_ticks = 0;
                    prev_frame = {};
                    continue;
                }
                detail::emit_info(ctx, "连续 2 帧检测到前方木码头禁区（前方 " +
                                           std::to_string(pier_state.ahead_px / 1000) + "k，脚下 " +
                                           std::to_string(eff_feet_px / 1000) +
                                           "k），启动斜前绕码头状态机……");
                bool pier_hit_inland_boundary = false;
                const bool bypassed = bypass_pier_obstacle(
                    ctx, stick, nav, side, coast_track_offset, deadline, eff_feet_px, seg_ai,
                    cfg.effective_continuous_sprint(), &pier_hit_inland_boundary, &shot_throttle, &pier_tuning);
                pier_bypass_cooldown_until = ctx.clock->now_s() + 3.0;
                pier_cooldown_from_failure = !bypassed;
                if (ctx.should_stop()) break;
                if (bypassed) {
                    dock_trap_failures.reset();
                    ++res.obstacle_bypasses;
                    pier_bypass_cooldown_until = ctx.clock->now_s() + 18.0;
                    pier_cooldown_from_failure = false;
                    post_pier_return_until = ctx.clock->now_s() + 14.0;
                    if (auto post_cap = ctx.frames->capture(); post_cap.ok()) {
                        const CoastalSceneSegment post_sc =
                            segment_coastal_scene(post_cap.value.view(), seg_ai, ctx.mapper, cfg.use_onnx, resolve_patrol_beach_seg(ctx, seg_ai, cfg.use_onnx), false);
                        if (post_sc.raw_deep_ocean_ratio < 0.05) {
                            return_seaward_after_bypass(ctx, stick, nav, side, coast_track_offset, 2.4, seg_ai, 0.0,
                                                        /*stop_on_pier=*/true);
                        }
                    }
                    if (use_contour_2d) {
                        contour_bump_boost_until = ctx.clock->now_s() + 3.5;
                    }
                    stall_ticks = 0;
                    boulder_streak = 0;
                    lost_coast_streak = 0;
                    glide_until = -1e9;
                    prev_ahead_x.reset();
                    prev_frame = {};
                    nav_trk.reset(ctx.clock->now_s());
                    continue;
                }
                if (ctx.clock->now_s() >= deadline) break;
                if (one_way) {
                    res.message = "单程遇木码头绕行受阻结束";
                    break;
                }
                // 进入深内陆绕桥前先核验是否已触内陆草地/雪地边界；一旦触界严禁再向内陆盲推，直接回岸后掉头。
                bool already_at_inland_edge = pier_hit_inland_boundary;
                if (!already_at_inland_edge) {
                    if (auto edge_cap = ctx.frames->capture(); edge_cap.ok() && !edge_cap.value.empty()) {
                        const CoastalSceneSegment edge_sc =
                            segment_coastal_scene(edge_cap.value.view(), seg_ai, ctx.mapper, cfg.use_onnx, resolve_patrol_beach_seg(ctx, seg_ai, cfg.use_onnx), false);
                        already_at_inland_edge = detail::should_abort_inland_bypass_for_terrain(
                            edge_cap.value.view(), edge_sc, edge_sc.ocean.ocean_ratio, /*blind_bridge_mode=*/true);
                    }
                }
                // 绕桥受阻后掉头前/后的坡道防贴脸护栏：严禁紧贴坡口原地 180° 掉头把脸直接转成正对上坡。
                auto pull_away_from_close_pier_before_turn = [&]() {
                    if (ctx.should_stop() || side == OceanSide::None) return;
                    auto pre_tcap = ctx.frames->capture();
                    if (!pre_tcap.ok() || pre_tcap.value.empty()) return;
                    const CoastalSceneSegment pre_tsc =
                        segment_coastal_scene(pre_tcap.value.view(), seg_ai, ctx.mapper, cfg.use_onnx, resolve_patrol_beach_seg(ctx, seg_ai, cfg.use_onnx), false);
                    const PierObstacleState pre_tpst = analyze_pier_obstacle(pre_tsc.pier_mask_small.view());
                    if (!is_pier_close_before_uturn(pre_tpst)) return;

                    const int pre_eff_feet_px = std::max(pre_tpst.near_feet_px, pre_tpst.under_feet_px);
                    detail::emit_warn(ctx, "绕桥受阻且仍紧贴木码头坡道口（前方 " +
                                               std::to_string(pre_tpst.ahead_px / 1000) + "k，脚下 " +
                                               std::to_string(pre_eff_feet_px / 1000) +
                                               "k），先沿内陆/后方拉离安全距离再掉头……");
                    const double pull_inland_ang = (side == OceanSide::Left) ? 0.0 : VirtualJoystick::kPi;
                    const double pull_back_inland_ang =
                        (side == OceanSide::Left) ? (VirtualJoystick::kPi * 0.25) : (VirtualJoystick::kPi * 0.75);
                    const double pull_back_ang = VirtualJoystick::kPi * 0.5;
                    bool hit_inland_edge =
                        (pre_tsc.inland_grass_ratio >= 0.06 || pre_tsc.inland_snow_ratio >= 0.08);
                    if (!hit_inland_edge && (pre_eff_feet_px >= 1500 || pre_tpst.in_no_go_zone)) {
                        (void)walk_coastal_guarded(ctx, stick, nav, pull_back_inland_ang, 0.45, side,
                                                   coast_track_offset, false, false, false, false, 0.0, 0.10, 3,
                                                   nullptr, /*stop_on_pier=*/false, seg_ai, false, 0.78,
                                                   /*stop_on_inland_terrain=*/true,
                                                   /*blind_bridge_terrain_guard=*/true, &hit_inland_edge);
                        if (pre_eff_feet_px >= 2000 && !ctx.should_stop()) {
                            (void)stick.tap_slot("jump_button", 0.04);
                        }
                    }
                    if (!ctx.should_stop() && !hit_inland_edge) {
                        (void)walk_coastal_guarded(ctx, stick, nav, pull_inland_ang, 0.45, side,
                                                   coast_track_offset, false, false, false, false, 0.0, 0.10, 3,
                                                   nullptr, /*stop_on_pier=*/false, seg_ai, false, 0.75,
                                                   /*stop_on_inland_terrain=*/true,
                                                   /*blind_bridge_terrain_guard=*/true, &hit_inland_edge);
                    }
                    if (!ctx.should_stop() && hit_inland_edge) {
                        // R30：内陆侧已近草地/雪地边界时，改沿来路纯后退拉离坡道口，严禁硬顶进草地。
                        (void)walk_coastal_guarded(ctx, stick, nav, pull_back_ang, 0.55, side,
                                                   coast_track_offset, false, false, false, false, 0.0, 0.10, 3,
                                                   nullptr, /*stop_on_pier=*/false, seg_ai, false, 0.75,
                                                   /*stop_on_inland_terrain=*/true,
                                                   /*blind_bridge_terrain_guard=*/true);
                    }
                };
                auto ensure_post_turn_not_facing_pier_ramp = [&](OceanSide fallback_side) {
                    const OceanSide guard_side = (side != OceanSide::None) ? side : fallback_side;
                    if (ctx.should_stop() || guard_side == OceanSide::None) return;
                    auto post_tcap = ctx.frames->capture();
                    if (!post_tcap.ok() || post_tcap.value.empty()) return;
                    const CoastalSceneSegment post_tsc =
                        segment_coastal_scene(post_tcap.value.view(), seg_ai, ctx.mapper, cfg.use_onnx, resolve_patrol_beach_seg(ctx, seg_ai, cfg.use_onnx), false);
                    const PierObstacleState post_tpst = analyze_pier_obstacle(post_tsc.pier_mask_small.view());
                    const int post_eff_feet_px = std::max(post_tpst.near_feet_px, post_tpst.under_feet_px);
                    if (!post_tpst.in_no_go_zone && post_tpst.ahead_px < 12000 &&
                        post_eff_feet_px < 1500 && !post_tpst.blocking_center) {
                        return;
                    }
                    // R30：掉头后若已见内陆草地/雪地，严禁再向内陆横移或把镜头 +220px 甩向草地；仅沿纯后方短退拉开坡口。
                    const bool post_inland_near =
                        (post_tsc.inland_grass_ratio >= 0.06 || post_tsc.inland_snow_ratio >= 0.08);
                    detail::emit_warn(ctx, "掉头后正前方仍对准木码头坡道（前方 " +
                                               std::to_string(post_tpst.ahead_px / 1000) +
                                               (post_inland_near ? "k），内陆草地临近，纯后退拉离坡口……"
                                                                 : "k），短距拉离坡口避开上坡……"));
                    const double post_inland_ang = (guard_side == OceanSide::Left) ? 0.0 : VirtualJoystick::kPi;
                    const double post_back_ang = VirtualJoystick::kPi * 0.5;
                    const double escape_ang = post_inland_near ? post_back_ang : post_inland_ang;
                    (void)walk_coastal_guarded(ctx, stick, nav, escape_ang, 0.40, guard_side, coast_track_offset,
                                               false, false, false, false, 0.0, 0.12, 3, nullptr,
                                               /*stop_on_pier=*/false, seg_ai, false, 0.78,
                                               /*stop_on_inland_terrain=*/true,
                                               /*blind_bridge_terrain_guard=*/true);
                };
                {
                    const int trap_rc = try_escape_trapped_on_dock();
                    if (trap_rc == 1) continue;
                    if (trap_rc == 2) break;
                }
                // R27: 严禁木码头直绕失败后再钻 2 阶深内陆绕桥走廊（易把角色推入港口内陆草坪/广场），
                // 若当前已偏离海面且出现草地/雪地则先回岸，再直接执行 S-curve 掉头沿开放海岸继续巡海。
                bool need_seaward_return = already_at_inland_edge;
                if (!need_seaward_return) {
                    if (auto post_cap = ctx.frames->capture(); post_cap.ok()) {
                        const CoastalSceneSegment post_sc =
                            segment_coastal_scene(post_cap.value.view(), seg_ai, ctx.mapper, cfg.use_onnx,
                                                  resolve_patrol_beach_seg(ctx, seg_ai, cfg.use_onnx), false);
                        if (post_sc.raw_deep_ocean_ratio < 0.05 &&
                            (post_sc.inland_grass_ratio >= 0.06 || post_sc.inland_snow_ratio >= 0.08)) {
                            need_seaward_return = true;
                        }
                    }
                }
                if (need_seaward_return) {
                    detail::emit_warn(ctx, "木码头绕行触及内陆边缘，先回岸再执行 S-curve 掉头（禁止深内陆绕桥）");
                    (void)return_seaward_after_bypass(ctx, stick, nav, side, coast_track_offset, 1.8, seg_ai, 0.0,
                                                      /*stop_on_pier=*/true);
                } else {
                    pull_away_from_close_pier_before_turn();
                    detail::emit_warn(ctx, "木码头直绕未通过，禁止深内陆钻行，直接执行 S-curve 掉头沿海岸巡海");
                }
                const OceanSide pre_turn_side = side;
                const bool turned_ok = do_turn_around();
                ensure_post_turn_not_facing_pier_ramp(pre_turn_side);
                if (turned_ok && !ctx.should_stop() && side != OceanSide::None) {
                    // R31：掉头后沿新方向贴海推进 1.2s 彻底甩开码头侧壁，避免下一帧仍看到旧码头侧壁再次触发掉头循环。
                    const double fwd_ang = -VirtualJoystick::kPi * 0.5;
                    const double clear_ang =
                        (side == OceanSide::Left) ? (fwd_ang - 0.14) : (fwd_ang + 0.14);
                    (void)walk_coastal_guarded(ctx, stick, nav, clear_ang, 1.20, side, coast_track_offset,
                                               false, false, false, false, 0.0, 0.12, 3, nullptr,
                                               /*stop_on_pier=*/false, seg_ai, false, 0.85,
                                               /*stop_on_inland_terrain=*/true,
                                               /*blind_bridge_terrain_guard=*/true);
                }
                const double post_turn_now = ctx.clock->now_s();
                pier_bypass_cooldown_until = post_turn_now + (turned_ok ? 10.0 : 1.5);
                pier_post_uturn_grace_until = turned_ok ? (post_turn_now + 5.5) : -1e9;
                pier_cooldown_from_failure = !turned_ok;
                prev_frame = {};
                continue;
            }
        } else {
            pier_seen_ticks = 0;
        }

        // 3. 全模式前方大面积近距离立体巨石/岩崖死角阻挡判定（严格排除沙滩/白雪/低矮礁石/木码头，
        //    且要求左右两侧均无可通行干沙滩走廊；不在原地转镜拍 walked_prev_tick=false 时跳过检测或清空计时，
        //    彻底杜绝海岸尽头巨石急弯处因间歇 force_pivot 把 close_boulder_sec 清零与误放行沙滩守护回切）：
        const double dt_boulder = std::clamp(now - last_boulder_eval_t, 0.0, 1.10);
        last_boulder_eval_t = now;
        Close3DBoulderHit b3d{};
        bool massive_boulder_face = false;
        if (!feet_on_real_pier && pier_state.ahead_px < pier_tuning.ahead_min_px &&
            pier_state.total_px < pier_tuning.total_min_px && now >= stall_grace_until) {
            b3d = detect_close_3d_boulder_block(fv, steer_mask_view, scene.pier_mask_small.view());
            // 复用当前水域掩膜（含 ONNX 海岸分割）复核左右近前走廊的真实海面封堵，
            // 避免黄昏纯 HSV 蓝绿水色失效时将海侧浪花/暖红浅水误计成可绕行干滩。
            const double left_corridor_water = compute_corridor_water_ratio(steer_mask_view, 440, 640, 160, 372);
            const double right_corridor_water = compute_corridor_water_ratio(steer_mask_view, 640, 840, 160, 372);
            const bool both_corridors_blocked = (b3d.left_walkable < 0.18 && b3d.right_walkable < 0.18);
            const bool sea_side_sealed_corridor =
                ((side == OceanSide::Right) && (b3d.left_walkable < 0.18) &&
                 (b3d.right_walkable < 0.26) && (right_corridor_water >= 0.10 || b3d.center_rock >= 0.42)) ||
                ((side == OceanSide::Left) && (b3d.right_walkable < 0.18) &&
                 (b3d.left_walkable < 0.26) && (left_corridor_water >= 0.10 || b3d.center_rock >= 0.42));
            // 跨光照/黄昏大立体巨石端壁补判：黄昏暗光下整块大岩面 V<=132 使 dark_share 达 0.95~1.00，
            // 依靠立体亮度跨度 v_span>=24、大面积高遮挡居中走廊与两侧无绕行干滩识别端壁，严防光滑低纹理沙滩误判。
            const bool dusk_or_large_boulder =
                (b3d.area_px_720 >= 55000) &&
                (b3d.bbox_w_720 >= 320) &&
                (b3d.bbox_h_720 >= 165) &&
                (b3d.center_rock >= 0.28) &&
                (b3d.v_span >= 24.0) &&
                (b3d.dark_share >= 0.15) &&
                (both_corridors_blocked || sea_side_sealed_corridor);
            // 夜间蓝灰高立体对比度近距巨石补判：
            // 视觉层已基于局部 3D 棱面梯度彻底排除光滑夜间平滩，贴脸蓝灰真岩壁因暗缝切割或斜顶岩鼻偶发在 22k/20% 边缘抖动，
            // 要求两侧走廊全封 (<18%) 且立体亮度跨度 v_span>=36，确保真礁 L/R 双侧稳定命中且平滑滩 0 误判。
            const bool high_contrast_close_rock =
                both_corridors_blocked &&
                (b3d.area_px_720 >= 22000) &&
                (b3d.bbox_w_720 >= 210) &&
                (b3d.bbox_h_720 >= 135) &&
                (b3d.center_rock >= 0.20) &&
                (b3d.v_span >= 36.0) &&
                (b3d.dark_share >= 0.15 && b3d.dark_share <= 0.94);
            // 端点 A 斜顶岩鼻压境识别（一侧大块立体礁石 + 海侧走廊全海无干滩通路）：
            // 仅刷新巨石压力窗与抖动宽限，避免在斜顶岩鼻期间误重按清零 place_history 或令 close_boulder_sec 瞬间跌零，
            // 不单独驱动巨石掉头，确保开阔平滩与木码头绕行 0 误报。
            const bool oblique_rock_nose_pressure =
                both_corridors_blocked &&
                (b3d.area_px_720 >= 28000) &&
                (b3d.v_span >= 36.0) &&
                (((side == OceanSide::Right) && (right_corridor_water >= 0.35)) ||
                 ((side == OceanSide::Left) && (left_corridor_water >= 0.35)));
            const bool boulder_wall_hit = b3d.detected || dusk_or_large_boulder || high_contrast_close_rock;
            massive_boulder_face =
                dusk_or_large_boulder &&
                (b3d.area_px_720 >= 85000) &&
                (b3d.center_rock >= 0.45) &&
                (b3d.bbox_w_720 >= 360) &&
                (b3d.bbox_h_720 >= 200);
            const bool center_rock_pressure =
                (b3d.area_px_720 >= 22000) && (b3d.center_rock >= 0.20) &&
                (b3d.bbox_w_720 >= 160) &&
                (b3d.left_walkable < 0.65 && b3d.right_walkable < 0.65);
            if (boulder_wall_hit || oblique_rock_nose_pressure || center_rock_pressure) {
                last_boulder_pressure_t = now;
            }
            std::erase_if(beach_guard_history, [&](const BeachGuardEvent& ev) {
                return (now - ev.wall_time) > 32.0;
            });
            const bool recent_bg_ping_pong = !beach_guard_history.empty();

            const bool boulder_active_tick = (walked_prev_tick || turn_in_place_ticks > 0 || close_boulder_sec > 0.0);
            // 物理真实沿海岸持续前向推进双保险：
            // 1) 当无沙滩守护压力、无 ORB 地标停滞预警、非原地转镜，且最近 2.8s 内经 ORB 实测确认真实前向位移 (>=34px/s)
            //    同时当前陆地仍在持续推进（光流前滚，或高速疾跑超 ±48px 块匹配量程致 shift=0 但 land_mad>=3.0 & mot>=6.0）时，
            //    抑制 massive_boulder_face / front_3d_boulder_press 瞬时打断飞奔角色；
            // 2) 若仅光流持续前滚但尚未拿到 ORB 确认（盲区窗口），将巨石掉头驻留门槛从 1.25s 抬升至 2.20s，
            //    杜绝 1.2s 内误杀疾跑，同时确保真撞上端点 A/B 巨石（光流停滞/地标预警/斜滑回切）仍稳定在 <8.0s 内脱困。
            const bool active_ground_advance =
                (last_step_had_fwd_scroll && (last_land_shift >= 10.0)) ||
                (last_land_mad >= 3.0 && last_scene_motion >= 6.0);
            const bool clean_fwd_flow =
                !recent_bg_ping_pong && !place_warned && (turn_in_place_ticks == 0) &&
                last_step_had_fwd_scroll && (last_scene_motion >= 4.5) && (last_land_shift >= 10.0);
            const bool confirmed_real_coast_cruise =
                !recent_bg_ping_pong && !place_warned && (turn_in_place_ticks == 0) &&
                ((now - last_orb_real_progress_t) <= 2.8) &&
                active_ground_advance;
            const bool front_3d_boulder_press =
                (b3d.detected && b3d.center_rock >= 0.25 && b3d.area_px_720 >= 22000) ||
                high_contrast_close_rock;
            const bool boulder_sliding_pinned =
                boulder_active_tick && !confirmed_real_coast_cruise &&
                (massive_boulder_face ||
                 (!clean_fwd_flow && front_3d_boulder_press) ||
                 (dusk_or_large_boulder &&
                  (!last_step_had_fwd_scroll || recent_bg_ping_pong || close_boulder_sec >= 0.40)));
            const bool boulder_pinned =
                boulder_active_tick &&
                (((last_scene_motion < 4.5 && last_land_shift < 10.0) || place_warned ||
                  (turn_in_place_ticks >= 2)) ||
                 boulder_sliding_pinned);
            const bool boulder_near_shadow =
                oblique_rock_nose_pressure ||
                (both_corridors_blocked &&
                 (b3d.area_px_720 >= 22000) &&
                 (b3d.center_rock >= 0.18) &&
                 (b3d.v_span >= 24.0));
            if (boulder_wall_hit && boulder_pinned) {
                close_boulder_sec += std::max(0.45, dt_boulder);
                boulder_miss_grace = 0;
            } else if (close_boulder_sec > 0.0 && boulder_active_tick && !confirmed_real_coast_cruise &&
                       ((boulder_near_shadow && boulder_miss_grace < 3) ||
                        (!boulder_near_shadow && boulder_miss_grace < 1 && !last_step_had_fwd_scroll))) {
                // 边界抖动宽限（1~3 帧）：避免端点 A 斜顶岩鼻期间仅因短时 det=0/center 边缘波动即把已累计计时跌零。
                ++boulder_miss_grace;
                close_boulder_sec = std::max(0.0, close_boulder_sec - dt_boulder * 0.08);
            } else {
                boulder_miss_grace = 0;
                const double decay_rate = boulder_near_shadow ? 0.25 : 0.65;
                close_boulder_sec = std::max(0.0, close_boulder_sec - dt_boulder * decay_rate);
            }
            PETIT_IF_DEBUG(
                if (b3d.area_px_720 >= 22000 && b3d.center_rock >= 0.18) {
                    PETIT_DBG_LOG(ctx, "[BOULDER] det=" + std::to_string(b3d.detected ? 1 : 0) +
                                           " hit=" + std::to_string(boulder_wall_hit ? 1 : 0) +
                                           " mass=" + std::to_string(massive_boulder_face ? 1 : 0) +
                                           " cruise=" + std::to_string(confirmed_real_coast_cruise ? 1 : 0) +
                                           " area=" + std::to_string(b3d.area_px_720 / 1000) +
                                           "k center=" + std::to_string(static_cast<int>(std::lround(b3d.center_rock * 100.0))) +
                                           "% lw=" + std::to_string(static_cast<int>(std::lround(b3d.left_walkable * 100.0))) +
                                           "% rw=" + std::to_string(static_cast<int>(std::lround(b3d.right_walkable * 100.0))) +
                                           "% lwc=" + std::to_string(static_cast<int>(std::lround(left_corridor_water * 100.0))) +
                                           "% rwc=" + std::to_string(static_cast<int>(std::lround(right_corridor_water * 100.0))) +
                                           "% dark=" + std::to_string(static_cast<int>(std::lround(b3d.dark_share * 100.0))) +
                                           "% mot=" + std::to_string(static_cast<int>(std::lround(last_scene_motion * 10.0))) +
                                           " shift=" + std::to_string(static_cast<int>(std::lround(last_land_shift))) +
                                           " pa=" + std::to_string(pier_state.ahead_px / 1000) +
                                           "k pt=" + std::to_string(pier_state.total_px / 1000) +
                                           "k pf=" + std::to_string(pier_state.under_feet_px / 1000) +
                                           "k bg=" + std::to_string(beach_guard_history.size()) +
                                           " sec=" + std::to_string(static_cast<int>(std::lround(close_boulder_sec * 100.0))) + "cs");
                }
            );
            if ((!scene.on_tidal_flat && scene.tidal_ratio < 0.25) ||
                (now - last_tidal_coral_dodge_t) >= 8.0) {
                tidal_coral_dodge_streak = 0;
            }
            const double required_boulder_sec = clean_fwd_flow ? 2.20 : 1.25;
            if (boulder_wall_hit && boulder_pinned && close_boulder_sec >= required_boulder_sec) {
                close_boulder_sec = 0.0;
                boulder_miss_grace = 0;
                // R79：码头保护盾——若前方/侧前已存在明显木码头/木斜坡像素（且非赶海珊瑚浅滩），
                // 严禁把码头木墙/阴影误判为巨石岩崖触发 180° 掉头，改为直接从陆侧（左/右对称）绕过码头！
                const bool pier_present_guard =
                    !on_coral_tidal_flat && side != OceanSide::None &&
                    (pier_state.ahead_px >= 8000 || pier_state.total_px >= 14000 ||
                     pier_state.side_front_px >= 9000 || pier_state.under_feet_px >= 2000);
                if (pier_present_guard) {
                    const std::string bypass_dir_label =
                        (side == OceanSide::Left) ? "右侧(陆侧)" : "左侧(陆侧)";
                    detail::emit_info(ctx, "前方为木码头/木斜坡结构（pa=" +
                                               std::to_string(pier_state.ahead_px / 1000) + "k pt=" +
                                               std::to_string(pier_state.total_px / 1000) +
                                               "k），禁止巨石误掉头，改从" + bypass_dir_label + "绕过……");
                    stick.release_camera(TouchReleaseReason::Interact);
                    stick.release_move(TouchReleaseReason::Interact);
                    sync_sprint_rearm_on_stick_drop();
                    nav_trk.flush_yaw();
                    stop_cruise_timing();
                    ++res.obstacle_bypass_attempts;
                    bool pier_hit_inland_boundary = false;
                    const bool bp_ok = bypass_pier_obstacle(
                        ctx, stick, nav, side, coast_track_offset, deadline, eff_feet_px, seg_ai,
                        cfg.effective_continuous_sprint(), &pier_hit_inland_boundary, &shot_throttle, &pier_tuning);
                    if (ctx.should_stop()) break;
                    pier_bypass_cooldown_until = ctx.clock->now_s() + (bp_ok ? 10.0 : 1.5);
                    if (bp_ok) {
                        pier_bypass_fail_streak = 0;
                        pier_cooldown_from_failure = false;
                        ++res.obstacle_bypasses;
                        detail::emit_info(ctx, "已从" + bypass_dir_label + "一次性绕过木桥/码头，继续沿海岸巡航");
                    } else {
                        ++pier_bypass_fail_streak;
                        pier_cooldown_from_failure = true;
                        const double back_inland = (side == OceanSide::Left)
                                                       ? (VirtualJoystick::kPi * 0.25)
                                                       : (VirtualJoystick::kPi * 0.75);
                        const double inland_ang = (side == OceanSide::Left) ? 0.0 : VirtualJoystick::kPi;
                        (void)walk_coastal_guarded(ctx, stick, nav, back_inland, 0.90, side, 50.0,
                                                   false, false, false, false, 0.0, 0.12, 3, nullptr,
                                                   false, seg_ai, false, 1.0, false, false);
                        if (!ctx.should_stop()) {
                            (void)walk_coastal_guarded(ctx, stick, nav, inland_ang, 0.90, side, 50.0,
                                                       false, false, false, false, 0.0, 0.12, 3, nullptr,
                                                       false, seg_ai, false, 1.0, false, false);
                        }
                    }
                    prev_frame = {};
                    continue;
                }
                // R75：赶海浅滩海葵区内的孤立褐色珊瑚礁石（<140k）不在深海边上；
                // 优先向海侧（深海边方向）短步贴回并越过礁石，既避免在礁石间 180° 打乒乓球，又把角色拉回无礁石的深海边。
                if ((scene.on_tidal_flat || scene.tidal_ratio >= 0.25) &&
                    b3d.area_px_720 < 140000 && side != OceanSide::None &&
                    tidal_coral_dodge_streak < 2) {
                    ++tidal_coral_dodge_streak;
                    last_tidal_coral_dodge_t = now;
                    detail::emit_info(ctx, "浅滩遇到独立珊瑚礁石（面积 " +
                                               std::to_string(b3d.area_px_720 / 1000) +
                                               "k），向深海边侧移绕开并贴回深海线（不触发 180° 掉头）……");
                    const double coral_back_sea = (side == OceanSide::Left)
                                                      ? (VirtualJoystick::kPi * 0.75)
                                                      : (VirtualJoystick::kPi * 0.25);
                    const double coral_seaward = (side == OceanSide::Left) ? VirtualJoystick::kPi : 0.0;
                    const double coral_fwd_sea = (side == OceanSide::Left)
                                                     ? (-VirtualJoystick::kPi * 0.65)
                                                     : (-VirtualJoystick::kPi * 0.35);
                    (void)walk_coastal_guarded(ctx, stick, nav, coral_back_sea, 0.40, side, 50.0,
                                               false, true, false, false, 0.0, 0.10, 3, nullptr,
                                               false, seg_ai, false, 0.90, false, false);
                    if (!ctx.should_stop()) {
                        (void)walk_coastal_guarded(ctx, stick, nav, coral_seaward, 0.85, side, 50.0,
                                                   false, true, true, false, 0.0, 0.10, 3, nullptr,
                                                   false, seg_ai, false, 0.95, false, false);
                    }
                    if (!ctx.should_stop()) {
                        (void)walk_coastal_guarded(ctx, stick, nav, coral_fwd_sea, 0.80, side, 50.0,
                                                   false, true, false, false, 0.0, 0.10, 3, nullptr,
                                                   true, seg_ai, false, 0.95, false, false);
                    }
                    prev_frame = {};
                    continue;
                }
                if (one_way) { res.message = "单程到达巨石崖壁尽头"; break; }
                {
                    JsonValue shot_meta = JsonValue::object();
                    shot_meta.set("area_px_720", b3d.area_px_720);
                    shot_meta.set("center_rock", b3d.center_rock);
                    shot_meta.set("scene_motion", last_scene_motion);
                    detail::emit_shot(ctx, "stuck", "boulder_3d", "boulder_3d", &shot_meta);
                }
                detail::emit_info(ctx, "前方持续受阻于近距离大面积立体巨石/岩崖（面积 " +
                                           std::to_string(b3d.area_px_720 / 1000) + "k，居中遮挡 " +
                                           std::to_string(static_cast<int>(std::lround(b3d.center_rock * 100.0))) +
                                           "%），自动退步转视角优雅掉头……");
                do_turn_around();
                prev_frame = {};
                continue;
            }
        } else {
            close_boulder_sec = 0.0;
            boulder_miss_grace = 0;
        }
        // 旧版纯 1D 无 ONNX 启发式仅作兼容回退。
        if (!use_contour_2d && !scene.from_onnx && pier_state.total_px < 2500 &&
            has_ahead_boulder_wall(fv, steer_mask_view)) {
            if (++boulder_streak >= 4) {
                if (one_way) { res.message = "单程到达礁石尽头"; break; }
                detail::emit_info(ctx, "1D 兼容模式连续 4 拍检测到前方礁石墙，执行 S-curve 掉头");
                do_turn_around();
                prev_frame = {};
                continue;
            }
        } else {
            boulder_streak = 0;
        }

        // 4. 2D 距离场等高线规划（消费 S3 tight_shore 推荐偏移 ~50px，常规巡航直接复用 s3_dec.plan_2d 零重复 EDT）：
        //    ONNX 模式下不再叠加自创 wading_bias，避免把紧贴海边的巡逻轨推向干沙滩。
        const double wading_bias = (!scene.used_coastal_seg_onnx && !scene.on_tidal_flat && coast.feet_water_ratio >= 0.45) ? 20.0 : 0.0;
        const double s3_base_offset = std::clamp(s3_dec.recommended_offset_px_720, 38.0, 90.0);
        const double contour_offset =
            std::clamp(s3_base_offset + ((now < contour_bump_boost_until) ? 65.0 : 0.0) + wading_bias,
                       38.0, 120.0);
        const double eff_contour_offset =
            pier_tuning.pure_yaw_steer_enabled
                ? 36.0
                : (scene.on_tidal_flat
                       ? std::min(contour_offset, 55.0)
                       : ((scene.tidal_ratio >= 0.05) ? std::min(contour_offset, 50.0) : contour_offset));
        const bool can_reuse_s3_plan =
            s3_dec.plan_2d.has_value() && !pier_state.detected &&
            std::abs(eff_contour_offset - s3_dec.recommended_offset_px_720) <= 3.0;
        const std::optional<Contour2DPlan> contour_plan =
            (use_contour_2d && (coast.ocean_ratio >= 0.03 || pier_state.detected) && side != OceanSide::None)
                ? (can_reuse_s3_plan
                       ? s3_dec.plan_2d
                       : plan_coastal_contour_2d(steer_mask_view, side, pier_mask.view(), eff_contour_offset,
                                                 (pier_state.detected || pier_tuning.pure_yaw_steer_enabled) ? 135.0 : 165.0,
                                                 280.0, 640.0, 420.0,
                                                 kDefaultPierExtraPadPx720, /*allow_pier_only=*/pier_state.detected))
                : std::nullopt;

        const auto glide = evaluate_bridge_glide(coast, prev_ahead_x);
        const bool contour_or_1d_lost =
            (coast.ocean_ratio < 0.03) || (!contour_plan.has_value() && glide.should_glide);
        const VisionTrustState vision_trust =
            vision_hysteresis.evaluate(now, frame_age_s, !contour_or_1d_lost && !s3_dec.ocean_lost);

        if (glide.abort_water_ahead && !contour_plan.has_value()) {
            glide_until = -1e9;
            if (pier_tuning.pure_yaw_steer_enabled && stick.is_multitouch() && side != OceanSide::None) {
                // R139：纯镜头模式下绝不松杆且绝不 185px 猛甩+横移退上干沙滩，仅保持正前微向陆顺转 26px 贴浪滑过。
                CruiseControlOptions aw_opts{};
                aw_opts.enforce_outer_ring = true;
                aw_opts.min_outer_ratio = VirtualJoystick::kMinOuterRingRatio;
                stick.set_motion_intent("coastal_cruise");
                (void)observed_cruise([&]() { return stick.drive_cruise(-VirtualJoystick::kPi * 0.5, 1.0, aw_opts); });
                const double gentle_away = (side == OceanSide::Left) ? 26.0 : -26.0;
                CameraSlewConfig aw_slew{};
                aw_slew.max_yaw_rate_px720_s = 580.0;
                aw_slew.max_yaw_accel_px720_s2 = 3200.0;
                const auto slew = stick.slew_camera(gentle_away, 0.0, /*keep_contact_held=*/true, aw_slew);
                if (slew.ok && std::abs(slew.applied_dx_720) > 0.5 && nav.active()) {
                    nav_trk.pending_cam_dx += slew.applied_dx_720;
                }
                prev_frame = {};
                ctx.clock->sleep_s(0.02);
                continue;
            }
            stick.release_camera(TouchReleaseReason::SharpTurn);
            stick.release_move(TouchReleaseReason::SharpTurn);
            const double away = (side == OceanSide::Left) ? 185.0 : -185.0;
            if (stick.drag_camera(away, 0.0, 3, 0.015, false)) {
                if (nav.active()) nav_trk.pending_cam_dx += away;
            }
            if (!ctx.should_stop()) {
                const double step_inland = (side == OceanSide::Left) ? 0.0 : VirtualJoystick::kPi;
                (void)stick.step_move(step_inland, 0.90, 0.38, true);
            }
            if (now - last_water_log_t >= 5.0) {
                last_water_log_t = now;
                detail::emit_info(ctx, "前方涉水风险，自动向内陆退回干滩并修正航向");
            }
            prev_frame = {};
            if (nav.active()) nav_trk.reset(ctx.clock->now_s());
            continue;
        } else if (contour_or_1d_lost) {
            ++lost_coast_streak;
            prev_raw_ocean_dist_px.reset();
            // 区分「真实过窄桥瞬间岸线跳变」与「常规失海/无等高线」：
            // evaluate_bridge_glide 在 ocean_ratio<0.03 或缺 steer_err 时恒置 should_glide=true，
            // 若继续拿 !glide.should_glide 门控下方向海探视与切入归岸，会使两段恢复逻辑 100% 成为死代码。
            const bool on_true_inland_turf =
                (scene.inland_grass_ratio >= 0.22 || scene.inland_snow_ratio >= 0.28);
            const bool true_bridge_jump_glide =
                glide.inland_jump && !glide.coast_lost && (coast.ocean_ratio >= 0.03);
            const bool pier_or_inland_risk_peek_pre =
                (pier_signal_valid &&
                 (pier_state.in_no_go_zone ||
                  pier_state.ahead_px >= 12000 || feet_on_real_pier)) ||
                scene.inland_grass_ratio >= 0.20 || scene.inland_snow_ratio >= 0.20;
            const int soft_keep_max_streak = stick.is_multitouch() ? 5 : ((scene.tidal_ratio >= 0.30) ? 3 : 2);
            const bool will_soft_keep_lost_peek =
                stick.is_multitouch() && side != OceanSide::None &&
                !on_true_inland_turf && !true_bridge_jump_glide &&
                !pier_or_inland_risk_peek_pre &&
                (lost_coast_streak >= 1 && lost_coast_streak <= soft_keep_max_streak);
            // 远海地平线返岸：多指保活窗口内优先走下方不断触 lost_peek 拉回海面，仅单指或第 2 拍以上才松杆走远海返岸。
            if (((!will_soft_keep_lost_peek && lost_coast_streak == 1) || lost_coast_streak == 2) &&
                coast.horizon_ocean_ratio >= 0.08 && !will_soft_keep_lost_peek) {
                stick.release_move();
                const auto hr = walk_coastal_guarded(ctx, stick, nav, -VirtualJoystick::kPi * 0.5, 2.2,
                                                     side, coast_track_offset,
                                                     /*stop_on_ocean=*/true, /*stop_on_front_ocean=*/true,
                                                     /*stop_on_shore_lane=*/false, /*stop_if_ocean_lost=*/false,
                                                     0.075, 0.12, 3, nullptr, false, seg_ai);
                if (hr == GuardWalkStatus::Stopped) break;
                if (hr == GuardWalkStatus::Ocean) {
                    lost_coast_streak = 0;
                    glide_until = -1e9;
                    prev_frame = {};
                    const double align_dx = (side == OceanSide::Left) ? 260.0 : -260.0;
                    if (stick.drag_camera(align_dx, 0.0, 4, 0.015, false)) {
                        nav::record_cam_drag_yaw(nav, align_dx);
                    }
                    detail::emit_info(ctx, "检测到前方远处海面，已直行贴回海岸线继续巡逻");
                    nav_trk.reset(ctx.clock->now_s());
                    continue;
                }
            }
            // 仅在真正过窄桥且仍有海面时短时滑行 1.2s；单帧抖动或即将进入多指保活 lost_peek 时绝不提前松杆断疾跑，
            // 仅在真丢海且无法保活时才以 StaleFrame 安全释放触点，严禁盲走冲入内陆。
            if (true_bridge_jump_glide) {
                if (glide_until < now) glide_until = now + 1.2;
            } else if (will_soft_keep_lost_peek && stick.is_move_held()) {
                stick.set_motion_intent("coastal_cruise");
            } else if (vision_trust == VisionTrustState::JitterHold && lost_coast_streak <= 1 &&
                       coast.ocean_ratio >= 0.015 && stick.is_moving()) {
                stick.set_motion_intent("jitter_hold");
            } else {
                glide_until = -1e9;
                stick.release_camera(TouchReleaseReason::StaleFrame);
                stick.release_move(TouchReleaseReason::StaleFrame);
                sync_sprint_rearm_on_stick_drop();
            }
            if (coast_patrol_use_map_nav && nav.active() && !did_nav_recovery && lost_coast_streak >= 6 &&
                now >= nav_trk.recovery_cooldown_until) {
                did_nav_recovery = true;
                nav_trk.flush_yaw();
                bool arrived = false;
                if (nav::try_nav_shore_recovery(ctx, stick, nav, cap.value, nav_trk.prev_frame, "coastal_fishing",
                                                nav.is_stalled(), /*target_missing=*/true,
                                                /*out_of_zone_only=*/false, nav_trk.recovery_stalls, arrived)) {
                    if (arrived) {
                        lost_coast_streak = 0;
                        bypass_stage = 0;
                        stall_ticks = 0;
                        glide_until = -1e9;
                    }
                    prev_frame = {};
                    nav_trk.reset(ctx.clock->now_s());
                    continue;
                }
                nav_trk.recovery_cooldown_until = now + 1.0;
            }
            if (now < post_pier_return_until && lost_coast_streak >= 3 && side != OceanSide::None &&
                !ctx.should_stop()) {
                if (petit::coastal::post_pier_return_has_water_sign(
                        scene.on_tidal_flat, scene.tidal_ratio, coast.feet_water_ratio,
                        coast.ahead_corridor_water_ratio)) {
                    detail::emit_info(ctx, "刚绕过木码头附近已有水线/浅滩迹象，禁止纯横切冲海，轻偏视角重锁海岸……");
                    const double peek_dx = (side == OceanSide::Left) ? -110.0 : 110.0;
                    if (stick.is_multitouch() && stick.is_move_held()) {
                        const double sea_nudge = (side == OceanSide::Left) ? -0.10 : 0.10;
                        const double post_walk = -VirtualJoystick::kPi * 0.5 + sea_nudge;
                        CruiseControlOptions post_opts{};
                        post_opts.enforce_outer_ring = true;
                        post_opts.min_outer_ratio =
                            cfg.effective_continuous_sprint() ? kSprintMinOuterRatio
                                                              : VirtualJoystick::kMinOuterRingRatio;
                        post_opts.sprint_requested =
                            cfg.effective_continuous_sprint() && sprint_state.last_visual_sprinting;
                        stick.set_motion_intent("coastal_cruise");
                        if (observed_cruise([&]() { return stick.drive_cruise(post_walk, 1.0, post_opts); })) {
                            bool post_vis_spr = false;
                            bool post_spr_fired = false;
                            update_continuous_sprint(fv, /*allow_sprint=*/false,
                                                     /*pier_hazard=*/true, post_vis_spr, post_spr_fired);
                        }
                        CameraSlewConfig post_slew_cfg{};
                        post_slew_cfg.max_yaw_rate_px720_s = 760.0;
                        post_slew_cfg.max_yaw_accel_px720_s2 = 3800.0;
                        const CameraSlewResult slew =
                            stick.slew_camera(peek_dx, 0.0, /*keep_contact_held=*/true, post_slew_cfg);
                        if (slew.ok && std::abs(slew.applied_dx_720) > 0.5) {
                            if (nav.active()) nav_trk.pending_cam_dx += slew.applied_dx_720;
                        }
                    } else {
                        stick.release_move();
                        nav_trk.flush_yaw();
                        if (stick.drag_camera(peek_dx, 0.0, 4, 0.014, false)) {
                            nav::record_cam_drag_yaw(nav, peek_dx);
                        }
                    }
                    smoothed_bearing_deg.reset();
                    cruise_yaw_ctrl.reset();
                    prev_frame = {};
                    ctx.clock->sleep_s(0.03);
                    continue;
                }
                if (!on_true_inland_turf && scene.inland_grass_ratio < 0.04 &&
                    scene.inland_snow_ratio < 0.06 &&
                    (pier_state.detected || pier_early_warning || pier_state.ahead_px >= 3000 ||
                     pier_state.near_feet_px >= 600)) {
                    detail::emit_info(ctx, "刚绕过木码头仍见码头边缘，保持沿岸直行拉开安全距再回贴海岸……");
                    const double inland_nudge = (side == OceanSide::Left) ? 0.06 : -0.06;
                    const double safe_walk_angle = -VirtualJoystick::kPi * 0.5 + inland_nudge;
                    if (stick.is_multitouch()) {
                        CruiseControlOptions safe_opts{};
                        safe_opts.enforce_outer_ring = true;
                        safe_opts.min_outer_ratio = cfg.effective_continuous_sprint()
                                                        ? kSprintMinOuterRatio
                                                        : VirtualJoystick::kMinOuterRingRatio;
                        safe_opts.sprint_requested =
                            cfg.effective_continuous_sprint() && sprint_state.last_visual_sprinting;
                        stick.set_motion_intent("coastal_cruise");
                        stick.drive_cruise(safe_walk_angle, 1.0, safe_opts);
                    }
                    ctx.clock->sleep_s(0.12);
                    continue;
                }
                stick.release_move();
                nav_trk.flush_yaw();
                detail::emit_info(ctx, "刚绕过木码头暂处于干沙滩盲区，斜前向海贴回水线（保护距 75px）……");
                if (return_seaward_after_bypass(ctx, stick, nav, side, coast_track_offset, 2.2, seg_ai, 75.0,
                                                /*stop_on_pier=*/true)) {
                    lost_coast_streak = 0;
                    false_lost_gate.reset();
                    glide_until = -1e9;
                    smoothed_bearing_deg.reset();
                    cruise_yaw_ctrl.reset();
                    prev_frame = {};
                    nav_trk.reset(ctx.clock->now_s());
                    continue;
                }
            }
            // 丢海恢复（仅在非真草地/雪地内陆时执行，真进入绿草/星草/雪地则快进至 completely_inland 立刻 180° 折返）：
            // - 多指第 1 拍（或浅滩/浪花边第 1..2 拍）严禁松左摇杆断疾跑，改为保活前推 + 柔和 slew_camera (±75px) 拉回海面，彻底消灭 pivot<->lost_peek 乒乓；
            // - 仅干沙滩第 2 拍或单指模式才松杆停冲并用较柔和步幅偏转视角；
            // - 第 3 拍主动向海侧/浅滩横切走近 (return_seaward_after_bypass，带码头防踩)，找回水线后沿原方向续巡。
            if (lost_coast_streak >= 1 && lost_coast_streak <= soft_keep_max_streak && side != OceanSide::None &&
                !on_true_inland_turf && !true_bridge_jump_glide && !ctx.should_stop()) {
                glide_until = -1e9;
                // 浅滩前方已见高占比纯深水 (>=35%) 或前方木码头明确遮挡海面时严禁继续向海侧偏头（避免直插木码头坡道V形夹角），
                // 改为向内陆侧偏转找回绕弯走廊（L/R 对称）；严禁用宽松 total_px，避免干沙/泥土误触发把角色拉向草地。
                const bool pier_blocking_ocean =
                    (pier_state.ahead_px >= 18000 || pier_state.in_no_go_zone ||
                     pier_state.under_feet_px >= 5000 ||
                     (pier_state.side_front_px >= 12000 && scene.inland_grass_ratio < 0.08));
                const bool tidal_bay_ahead =
                    (scene.on_tidal_flat && (deep_ahead_water_ratio >= 0.35)) ||
                    pier_blocking_ocean;
                // R103 全天候浅滩抗闪烁：早晨/白天/黄昏/夜晚光照变化下，浅滩区域常出现 deep 瞬降为 0% 但 tidal 仍 >=35% 的语义抖动。
                // 此时角色仍在浅滩水域边，严禁大角度 (-32°/-38°) 猛拐把角色按进深海空气墙拐角卡死；
                // 改为轻柔探海 (12px/18px + 10° 轻贴海)，仅在真离海 (tidal<35% 或见草/雪) 时加大向海拉回。
                const bool tidal_shallow_flicker =
                    (scene.tidal_ratio >= 0.35) &&
                    (scene.inland_grass_ratio < 0.08) && (scene.inland_snow_ratio < 0.12);
                const bool tidal_single_frame_flicker = (lost_coast_streak == 1) && tidal_shallow_flicker;
                const bool tidal_second_frame_gentle = (lost_coast_streak == 2) && tidal_shallow_flicker;
                const bool soft_keep_move = will_soft_keep_lost_peek;
                const bool dry_zero_water =
                    !pier_blocking_ocean && (coast.ocean_ratio < 0.02) && (scene.tidal_ratio < 0.15);
                const double dry_ramp_mag =
                    pier_blocking_ocean
                        ? ((lost_coast_streak == 1) ? 24.0 : 32.0)
                        : (dry_zero_water
                               ? ((lost_coast_streak == 1) ? 48.0 : ((lost_coast_streak == 2) ? 64.0 : 72.0))
                               : ((lost_coast_streak == 1) ? 36.0 : ((lost_coast_streak == 2) ? 48.0 : 58.0)));
                const double peek_mag =
                    pier_tuning.pure_yaw_steer_enabled
                        ? (soft_keep_move ? dry_ramp_mag : 64.0)
                        : (tidal_single_frame_flicker
                               ? 18.0
                               : (tidal_second_frame_gentle
                                      ? 28.0
                                      : (soft_keep_move
                                             ? ((!tidal_bay_ahead && coast.ocean_ratio < 0.08)
                                                    ? ((scene.tidal_ratio >= 0.35) ? 65.0 : 75.0)
                                                    : ((scene.tidal_ratio >= 0.35) ? 55.0 : 65.0))
                                             : 120.0)));
                const double peek_dx = tidal_bay_ahead
                                           ? ((side == OceanSide::Left) ? peek_mag : -peek_mag)
                                           : ((side == OceanSide::Left) ? -peek_mag : peek_mag);
                PETIT_DBG_LOG(
                    ctx, "[PATROL_EVT] lost_peek streak=" + std::to_string(lost_coast_streak) +
                             " side=" + (side == OceanSide::Left ? "L" : "R") +
                             " keep=" + std::to_string(soft_keep_move ? 1 : 0) +
                             " oc=" + std::to_string(static_cast<int>(std::lround(coast.ocean_ratio * 100.0))) +
                             "% deep=" + std::to_string(static_cast<int>(std::lround(scene.raw_deep_ocean_ratio * 100.0))) +
                             "% tr=" + std::to_string(static_cast<int>(std::lround(scene.tidal_ratio * 100.0))) +
                             "% aw=" + std::to_string(static_cast<int>(std::lround(coast.ahead_corridor_water_ratio * 100.0))) +
                             "% grass=" + std::to_string(static_cast<int>(std::lround(scene.inland_grass_ratio * 100.0))) +
                             "% dx=" + std::to_string(static_cast<int>(std::lround(peek_dx))) + "px");
                if (soft_keep_move) {
                    // R129：纯镜头模式下丢海探视同样锁死左摇杆正前 0°，仅靠右手平滑小步转镜找回海面。
                    const double sea_nudge_rad =
                        pier_tuning.pure_yaw_steer_enabled
                            ? 0.0
                            : (tidal_single_frame_flicker
                                   ? 0.18
                                   : (tidal_second_frame_gentle
                                          ? 0.24
                                          : (tidal_shallow_flicker ? 0.30 : 0.62)));
                    const double sea_nudge = tidal_bay_ahead
                                                 ? 0.0
                                                 : ((side == OceanSide::Left) ? -sea_nudge_rad : sea_nudge_rad);
                    const double peek_walk_angle = -VirtualJoystick::kPi * 0.5 + sea_nudge;
                    const double peek_walk_mag = 1.0;
                    CruiseControlOptions peek_opts{};
                    peek_opts.enforce_outer_ring = true;
                    peek_opts.min_outer_ratio =
                        cfg.effective_continuous_sprint() ? kSprintMinOuterRatio : VirtualJoystick::kMinOuterRingRatio;
                    peek_opts.sprint_requested =
                        cfg.effective_continuous_sprint() && sprint_state.last_visual_sprinting;
                    stick.set_motion_intent("coastal_cruise");
                    if (observed_cruise([&]() {
                            return stick.drive_cruise(peek_walk_angle, peek_walk_mag, peek_opts);
                        })) {
                        commanded_walk = true;
                        walk_angle = peek_walk_angle;
                        walk_mag = peek_walk_mag;
                        bool peek_vis_spr = false;
                        bool peek_spr_fired = false;
                        const bool allow_peek_spr =
                            !pier_tuning.pure_yaw_steer_enabled &&
                            !route_recast.active() && stall_ticks == 0 && coastal_fish_confirm_streak == 0 &&
                            coast.ahead_corridor_water_ratio < 0.45;
                        update_continuous_sprint(fv, allow_peek_spr, /*pier_early_warning_now=*/false,
                                                 peek_vis_spr, peek_spr_fired);
                    }
                    CameraSlewConfig peek_slew_cfg{};
                    peek_slew_cfg.max_yaw_rate_px720_s = pier_tuning.pure_yaw_steer_enabled ? 720.0 : 1050.0;
                    peek_slew_cfg.max_yaw_accel_px720_s2 = pier_tuning.pure_yaw_steer_enabled ? 3200.0 : 4800.0;
                    const auto slew = stick.slew_camera(peek_dx, 0.0, /*keep_contact_held=*/true, peek_slew_cfg);
                    if (slew.ok && std::abs(slew.applied_dx_720) > 0.5) {
                        if (nav.active()) nav_trk.pending_cam_dx += slew.applied_dx_720;
                    }
                    ctx.clock->sleep_s(0.02);
                } else {
                    stick.release_camera(TouchReleaseReason::StaleFrame);
                    stick.release_move(TouchReleaseReason::StaleFrame);
                    sync_sprint_rearm_on_stick_drop();
                    smoothed_bearing_deg.reset();
                    cruise_yaw_ctrl.reset();
                    if (stick.drag_camera(peek_dx, 0.0, 4, 0.012, false)) {
                        if (nav.active()) nav_trk.pending_cam_dx += peek_dx;
                    }
                    ctx.clock->sleep_s(0.05);
                }
                continue;
            }
            if (lost_coast_streak == (soft_keep_max_streak + 1) && side != OceanSide::None &&
                !on_true_inland_turf && !true_bridge_jump_glide && !ctx.should_stop()) {
                glide_until = -1e9;
                stick.release_camera(TouchReleaseReason::StaleFrame);
                stick.release_move(TouchReleaseReason::StaleFrame);
                sync_sprint_rearm_on_stick_drop();
                nav_trk.flush_yaw();
                // 浅滩前方已见高占比纯深水 (>=35%) 时，说明角色正顶向深水凹湾边缘而非远离海岸，
                // 严禁执行 return_seaward_after_bypass 往深水里切，改为向内陆侧偏转并斜步脱离深水凹湾（L/R 对称）。
                if (scene.on_tidal_flat && deep_ahead_water_ratio >= 0.35) {
                    detail::emit_info(ctx, "浅滩前方已见高占比深水凹湾，改为向内陆侧偏转脱离深水边界……");
                    const double away_dx = (side == OceanSide::Left) ? 185.0 : -185.0;
                    if (stick.drag_camera(away_dx, 0.0, 4, 0.014, false)) {
                        nav::record_cam_drag_yaw(nav, away_dx);
                    }
                    const double step_inland_diag =
                        (side == OceanSide::Left) ? (-VirtualJoystick::kPi * 0.25) : (-VirtualJoystick::kPi * 0.75);
                    (void)stick.step_move(step_inland_diag, 0.92, 0.45, /*release_after=*/true);
                    nav::record_kinematic_step(nav, step_inland_diag, 0.92, 0.45);
                    lost_coast_streak = 0;
                    smoothed_bearing_deg.reset();
                    cruise_yaw_ctrl.reset();
                    prev_raw_bearing_deg.reset();
                    prev_frame = {};
                    nav_trk.reset(ctx.clock->now_s());
                    continue;
                }
                // 若角色本就踩在宽浅滩上 (scene.on_tidal_flat) 且前方无深水阻挡，向深水侧横移贴近并微回正。
                detail::emit_info(ctx, scene.on_tidal_flat
                                           ? "宽浅滩外侧深水线暂出视野，向深水侧轻切重锁水线……"
                                           : "干沙滩暂时偏离水线，主动向海侧/浅滩切入重锁海岸……");
                if (return_seaward_after_bypass(ctx, stick, nav, side, coast_track_offset,
                                                scene.on_tidal_flat ? 1.4 : 2.1, seg_ai,
                                                /*target_max_ocean_dist_px=*/80.0, /*stop_on_pier=*/true)) {
                    lost_coast_streak = 0;
                    glide_until = -1e9;
                    smoothed_bearing_deg.reset();
                    cruise_yaw_ctrl.reset();
                    prev_raw_bearing_deg.reset();
                    prev_frame = {};
                    const double align_dx = (side == OceanSide::Left) ? 135.0 : -135.0;
                    if (stick.drag_camera(align_dx, 0.0, 4, 0.014, false)) {
                        nav::record_cam_drag_yaw(nav, align_dx);
                    }
                    nav_trk.reset(ctx.clock->now_s());
                    continue;
                }
            }
            if (lost_coast_streak >= 6 && (deadline - ctx.clock->now_s() >= 3.5)) {
                stick.release_move();
                nav_trk.flush_yaw();
                // 综合 S3 内陆草地/雪地/全天候沙滩与浪花浅滩护栏：
                // 0 草/0 雪的浅滩、浪花水线或湿暗沙滩严禁误判内陆触发无端中段 180° 折返（转交下方平视扫海重锁）；
                // 真正进入绿草/星草/雪地无水区立即 180° 折返。
                const bool completely_inland = should_trigger_completely_inland_uturn(
                    s3_dec.ocean_lost_reason == petit::coastal::CoastalOceanLostReason::InlandNoWater,
                    scene.raw_deep_ocean_ratio,
                    scene.ocean.ocean_ratio,
                    coast.horizon_ocean_ratio,
                    scene.beach_sand_ratio,
                    scene.inland_grass_ratio,
                    scene.inland_snow_ratio,
                    scene.on_tidal_flat,
                    scene.tidal_ratio);
                // 视野里彻底没海：已经走进内陆了。先 180° 掉头沿来路折返，再按需复核找海。
                if (completely_inland) {
                    const OceanSide pre_inland_side = side;
                    bool turn_done = false;
                    bool turn_flipped_side = false;
                    OceanSide expected_new_side = side;
                    if (now < post_pier_return_until) {
                        if (petit::coastal::post_pier_return_has_water_sign(
                                scene.on_tidal_flat, scene.tidal_ratio, coast.feet_water_ratio,
                                coast.ahead_corridor_water_ratio)) {
                            detail::emit_info(ctx, "刚绕过木码头附近已有水线迹象，轻偏视角重锁海岸（禁止纯横切或 180° 折返）……");
                            const double peek_dx = (side == OceanSide::Left) ? -120.0 : 120.0;
                            if (stick.drag_camera(peek_dx, 0.0, 4, 0.014, false)) {
                                nav::record_cam_drag_yaw(nav, peek_dx);
                            }
                            smoothed_bearing_deg.reset();
                            cruise_yaw_ctrl.reset();
                            prev_frame = {};
                            ctx.clock->sleep_s(0.05);
                            continue;
                        }
                        detail::emit_info(ctx, "刚绕过木码头仍偏干沙滩，沿原海侧归岸（保护距 75px，禁止 180° 折返撞回码头）……");
                        return_seaward_after_bypass(ctx, stick, nav, side, coast_track_offset, 2.4, seg_ai, 75.0,
                                                    /*stop_on_pier=*/true);
                    } else {
                        petit::coastal::FalseLostSeaRecheckInput pre_recheck{};
                        pre_recheck.raw_deep_ocean_ratio = scene.raw_deep_ocean_ratio;
                        pre_recheck.ocean_ratio = scene.ocean.ocean_ratio;
                        pre_recheck.on_tidal_flat = scene.on_tidal_flat;
                        pre_recheck.horizon_ocean_ratio = coast.horizon_ocean_ratio;
                        pre_recheck.inland_grass_ratio = scene.inland_grass_ratio;
                        pre_recheck.inland_snow_ratio = scene.inland_snow_ratio;
                        if (petit::coastal::should_recheck_false_lost_sea(pre_recheck) &&
                            !ctx.should_stop() && ctx.clock->now_s() < deadline) {
                            const bool up_ok = stick.drag_camera(0.0, -135.0, 5, 0.014, false);
                            bool recheck_saw_sea = false;
                            if (up_ok) {
                                ctx.clock->sleep_s(0.12);
                            }
                            if (up_ok && !ctx.should_stop() && ctx.clock->now_s() < deadline) {
                                if (auto rcap = ctx.frames->capture(); rcap.ok() && !rcap.value.empty()) {
                                    const ImageView rfv = rcap.value.view();
                                    const CoastalSceneSegment rsc = segment_coastal_scene(
                                        rfv, seg_ai, ctx.mapper, cfg.use_onnx,
                                        resolve_patrol_beach_seg(ctx, seg_ai, cfg.use_onnx), false);
                                    petit::coastal::FalseLostSeaRecheckInput post_recheck{};
                                    post_recheck.raw_deep_ocean_ratio = rsc.raw_deep_ocean_ratio;
                                    post_recheck.ocean_ratio = rsc.ocean.ocean_ratio;
                                    post_recheck.on_tidal_flat = rsc.on_tidal_flat;
                                    post_recheck.inland_grass_ratio = rsc.inland_grass_ratio;
                                    post_recheck.inland_snow_ratio = rsc.inland_snow_ratio;
                                    if (!rsc.ocean.mask_small.empty()) {
                                        post_recheck.horizon_ocean_ratio =
                                            ahead_horizon_ocean_ratio(rsc.ocean.mask_small.view());
                                        const CoastlineAnalysis rca = analyze_coastline(
                                            rsc.ocean.mask_small.view(), side, coast_track_offset);
                                        post_recheck.horizon_ocean_ratio =
                                            std::max(post_recheck.horizon_ocean_ratio, rca.horizon_ocean_ratio);
                                        post_recheck.ocean_ratio = std::max(post_recheck.ocean_ratio, rca.ocean_ratio);
                                    }
                                    recheck_saw_sea = petit::coastal::false_lost_sea_confirmed_sea(post_recheck);
                                }
                            }
                            if (recheck_saw_sea) {
                                const double return_press =
                                    pitch_guard.compute_return_press_px(135.0, 70.0, ctx.clock->now_s());
                                (void)stick.drag_camera(0.0, return_press, 4, 0.014, false);
                                lost_coast_streak = 0;
                                false_lost_gate.reset();
                                smoothed_bearing_deg.reset();
                                cruise_yaw_ctrl.reset();
                                prev_raw_bearing_deg.reset();
                                prev_frame = {};
                                detail::emit_info(ctx, "轻抬头复核确认前方仍有浅海/白浪（假丢海），保留安全俯角跳过 180° 掉头");
                                continue;
                            }
                            if (up_ok) {
                                (void)stick.drag_camera(0.0, 135.0, 5, 0.014, false);
                            }
                            if (!false_lost_gate.note(true)) {
                                detail::emit_info(ctx, "轻抬头复核仍未见海面，等待第 2 拍确认后再决定是否 180° 掉头……");
                                prev_frame = {};
                                continue;
                            }
                        }
                        false_lost_gate.reset();
                        // 草地/雪地反向自修复：仅在真正误入内陆草地/雪地（且非开阔浅滩）时执行；
                        // 先向已知海侧轻转视角并即时复采，若已见真海直接重锁；否则按短步（1.0s）分段逃离，
                        // 一旦回到低草沙滩（<10%）或浅滩（tr>=20%）立即停步找海，若草/雪占比反增则立刻中断防止越走越深。
                        bool self_healed_to_sea = false;
                        bool returned_to_beach = false;
                        // r107：若当前视野已有明显浅滩/浪花（tidal_ratio >= 20%），说明角色仍在窄滩海边（并非深入内陆），
                        // 严禁落入下方 force_inland_180 强制 180° 掉头把角色拧回刚离开的码头/草坡，
                        // 先向已知海侧轻偏视角重锁海面；若仍未见深海则置 returned_to_beach 走就地平视找海。
                        if (scene.tidal_ratio >= 0.20 &&
                            scene.raw_deep_ocean_ratio < 0.06 && coast.ocean_ratio < 0.10 &&
                            !ctx.should_stop() && ctx.clock->now_s() < deadline) {
                            const OceanSide esc_side = (side != OceanSide::None) ? side : last_known_side;
                            if (esc_side != OceanSide::None) {
                                const double sea_look_dx = (esc_side == OceanSide::Left) ? -125.0 : 125.0;
                                if (stick.drag_camera(sea_look_dx, 0.0, 4, 0.014, false)) {
                                    nav::record_cam_drag_yaw(nav, sea_look_dx);
                                }
                                if (auto rc_tr = ctx.frames->capture(); rc_tr.ok() && !rc_tr.value.empty()) {
                                    const CoastalSceneSegment rsc_tr = segment_coastal_scene(
                                        rc_tr.value.view(), seg_ai, ctx.mapper, cfg.use_onnx,
                                        resolve_patrol_beach_seg(ctx, seg_ai, cfg.use_onnx), false);
                                    if (rsc_tr.raw_deep_ocean_ratio >= 0.035 || rsc_tr.ocean.ocean_ratio >= 0.06) {
                                        side = esc_side;
                                        last_known_side = side;
                                        coastal_tracker.reset(side);
                                        smoothed_bearing_deg.reset();
                                        cruise_yaw_ctrl.reset();
                                        prev_raw_bearing_deg.reset();
                                        lost_coast_streak = 0;
                                        prev_frame = {};
                                        self_healed_to_sea = true;
                                        PETIT_DBG_LOG(
                                            ctx, "[PATROL_EVT] tidal_beach_peek_ok side=" +
                                                     std::string(side == OceanSide::Left ? "L" : "R") +
                                                     " tr=" + std::to_string(static_cast<int>(std::lround(scene.tidal_ratio * 100.0))) +
                                                     "% oc=" + std::to_string(static_cast<int>(std::lround(rsc_tr.ocean.ocean_ratio * 100.0))) +
                                                     "% deep=" + std::to_string(static_cast<int>(std::lround(rsc_tr.raw_deep_ocean_ratio * 100.0))) +
                                                     "%（浅滩视野存在，向海侧偏镜重锁，禁止误判内陆掉头）");
                                    }
                                }
                            }
                            if (!self_healed_to_sea) {
                                returned_to_beach = true;
                                PETIT_DBG_LOG(
                                    ctx, "[PATROL_EVT] tidal_beach_hold tr=" +
                                             std::to_string(static_cast<int>(std::lround(scene.tidal_ratio * 100.0))) +
                                             "%（浅滩仍在视野内，跳过 180° 内陆折返转就地扫海）");
                            }
                        }
                        if (!self_healed_to_sea && !returned_to_beach &&
                            (scene.inland_grass_ratio >= 0.16 || scene.inland_snow_ratio >= 0.18) &&
                            scene.raw_deep_ocean_ratio < 0.06 && coast.ocean_ratio < 0.10 &&
                            scene.tidal_ratio < 0.20 &&
                            !ctx.should_stop() && ctx.clock->now_s() < deadline) {
                            const OceanSide esc_side = (side != OceanSide::None) ? side : last_known_side;
                            Image cur_esc_frame;
                            Image cur_esc_pier;
                            bool has_cur_esc = false;
                            double prev_inland_ratio = std::max(scene.inland_grass_ratio, scene.inland_snow_ratio);
                            if (esc_side != OceanSide::None) {
                                const double sea_look_dx = (esc_side == OceanSide::Left) ? -135.0 : 135.0;
                                if (stick.drag_camera(sea_look_dx, 0.0, 4, 0.014, false)) {
                                    nav::record_cam_drag_yaw(nav, sea_look_dx);
                                }
                                if (auto rc0 = ctx.frames->capture(); rc0.ok() && !rc0.value.empty()) {
                                    cur_esc_frame = std::move(rc0.value);
                                    const CoastalSceneSegment rsc0 = segment_coastal_scene(
                                        cur_esc_frame.view(), seg_ai, ctx.mapper, cfg.use_onnx,
                                        resolve_patrol_beach_seg(ctx, seg_ai, cfg.use_onnx), false);
                                    cur_esc_pier = rsc0.pier_mask_small.clone();
                                    has_cur_esc = true;
                                    prev_inland_ratio = std::max(rsc0.inland_grass_ratio, rsc0.inland_snow_ratio);
                                    if (rsc0.raw_deep_ocean_ratio >= 0.05 || rsc0.ocean.ocean_ratio >= 0.10) {
                                        side = esc_side;
                                        last_known_side = side;
                                        coastal_tracker.reset(side);
                                        smoothed_bearing_deg.reset();
                                        cruise_yaw_ctrl.reset();
                                        prev_raw_bearing_deg.reset();
                                        lost_coast_streak = 0;
                                        prev_frame = {};
                                        self_healed_to_sea = true;
                                        PETIT_DBG_LOG(
                                            ctx, "[PATROL_EVT] inland_escape_peek_ok side=" +
                                                     std::string(side == OceanSide::Left ? "L" : "R") +
                                                     " oc=" + std::to_string(static_cast<int>(std::lround(rsc0.ocean.ocean_ratio * 100.0))) +
                                                     "% deep=" + std::to_string(static_cast<int>(std::lround(rsc0.raw_deep_ocean_ratio * 100.0))) +
                                                     "%（向海侧转镜即见真海，免掉头直接重锁）");
                                    }
                                }
                            }
                            double last_valid_escape_angle =
                                (esc_side == OceanSide::Left)
                                    ? VirtualJoystick::kPi
                                    : ((esc_side == OceanSide::Right) ? 0.0 : (-VirtualJoystick::kPi * 0.5));
                            double deflect_rad = 0.0;
                            for (int seg_i = 0; !self_healed_to_sea && seg_i < 4 && !ctx.should_stop(); ++seg_i) {
                                const double seg_s = std::min(1.0, std::max(0.0, deadline - ctx.clock->now_s()));
                                if (seg_s <= 0.15) break;
                                const ImageView esc_fv = has_cur_esc ? cur_esc_frame.view() : fv;
                                const ImageView esc_pm = has_cur_esc ? cur_esc_pier.view() : scene.pier_mask_small.view();
                                const auto esc = detail::detect_inland_escape_vector(
                                    esc_fv, esc_pm, last_valid_escape_angle, esc_side,
                                    /*include_night_teal_turf=*/true);
                                if (!esc.decision.valid && seg_i == 0) {
                                    break;
                                }
                                if (esc.decision.valid) {
                                    last_valid_escape_angle = esc.decision.walk_angle_rad;
                                }
                                const double walk_a = esc.decision.walk_angle_rad + deflect_rad;
                                PETIT_IF_DEBUG(
                                    const int walk_deg = static_cast<int>(std::lround(walk_a * 180.0 / VirtualJoystick::kPi));
                                    PETIT_DBG_LOG(
                                        ctx, "[PATROL_EVT] inland_escape seg=" + std::to_string(seg_i + 1) +
                                                 " side=" + (esc_side == OceanSide::Left ? "L" : (esc_side == OceanSide::Right ? "R" : "?")) +
                                                 " grass=" + std::to_string(static_cast<int>(std::lround(esc.grass_ratio * 100.0))) +
                                                 "% snow=" + std::to_string(static_cast<int>(std::lround(esc.snow_ratio * 100.0))) +
                                                 "% walk=" + std::to_string(walk_deg) + "°");
                                );
                                const auto wr = walk_coastal_guarded(
                                    ctx, stick, nav, walk_a, seg_s,
                                    OceanSide::None, coast_track_offset,
                                    /*stop_on_ocean=*/true, /*stop_on_front_ocean=*/true,
                                    /*stop_on_shore_lane=*/false, /*stop_if_ocean_lost=*/false,
                                    0.06, 0.12, 3, nullptr, /*stop_on_pier=*/true, seg_ai,
                                    /*require_deep_ocean_stop=*/true);
                                if (wr == GuardWalkStatus::Stopped) break;
                                if (auto rc = ctx.frames->capture(); rc.ok() && !rc.value.empty()) {
                                    cur_esc_frame = std::move(rc.value);
                                    const ImageView rfv = cur_esc_frame.view();
                                    const CoastalSceneSegment rsc = segment_coastal_scene(
                                        rfv, seg_ai, ctx.mapper, cfg.use_onnx,
                                        resolve_patrol_beach_seg(ctx, seg_ai, cfg.use_onnx), false);
                                    cur_esc_pier = rsc.pier_mask_small.clone();
                                    has_cur_esc = true;
                                    const ImageView r_deep = rsc.raw_deep_mask_small.empty()
                                                                 ? rsc.ocean.mask_small.view()
                                                                 : rsc.raw_deep_mask_small.view();
                                    const Image r_ext = extend_ocean_with_surf(rfv, r_deep, rsc.pier_mask_small.view());
                                    const Image r_deep_hud =
                                        petit::coastal::CoastalContourTracker::apply_mobile_hud_mask(r_deep, ctx.mapper);
                                    const Image r_ext_hud =
                                        petit::coastal::CoastalContourTracker::apply_mobile_hud_mask(r_ext.view(), ctx.mapper);
                                    const ScanLockOceanValidity rv = evaluate_scan_lock_ocean_validity(
                                        r_deep_hud.view(), r_ext_hud.view(),
                                        rsc.raw_deep_ocean_ratio, rsc.ocean.ocean_ratio,
                                        rsc.on_tidal_flat, rsc.tidal_ratio,
                                        rsc.beach_sand_ratio, rsc.inland_grass_ratio, rsc.inland_snow_ratio,
                                        /*deep_confirm_min=*/0.035, /*allow_seg_ratio_boost=*/true);
                                    const double cur_inland = std::max(rsc.inland_grass_ratio, rsc.inland_snow_ratio);
                                    if (rv.valid && rv.confirmed_side != OceanSide::None && cur_inland < 0.25) {
                                        side = rv.confirmed_side;
                                        last_known_side = side;
                                        coastal_tracker.reset(side);
                                        smoothed_bearing_deg.reset();
                                        cruise_yaw_ctrl.reset();
                                        prev_raw_bearing_deg.reset();
                                        lost_coast_streak = 0;
                                        prev_frame = {};
                                        self_healed_to_sea = true;
                                        PETIT_DBG_LOG(
                                            ctx, "[PATROL_EVT] inland_escape_ok seg=" + std::to_string(seg_i + 1) +
                                                     " side=" + (side == OceanSide::Left ? "L" : "R") +
                                                     "（草地/雪地反向自修复已返回海边）");
                                        break;
                                    }
                                    // 已回到低草沙滩或浅滩：立刻停止盲走，交由下方平视扫海就地重锁海面，防止冲过窄滩再次钻进草地。
                                    // R126: 仅在草/雪占比本身已降到 <22% 时才信任 tidal_ratio>=20%，防止假浅滩在 50% 草地上提前中止逃离。
                                    if (cur_inland < 0.10 || (rsc.tidal_ratio >= 0.20 && cur_inland < 0.22)) {
                                        returned_to_beach = true;
                                        PETIT_DBG_LOG(
                                            ctx, "[PATROL_EVT] inland_escape_beach seg=" + std::to_string(seg_i + 1) +
                                                     " inland=" + std::to_string(static_cast<int>(std::lround(cur_inland * 100.0))) +
                                                     "% tr=" + std::to_string(static_cast<int>(std::lround(rsc.tidal_ratio * 100.0))) +
                                                     "%（已回到滩面，停止盲走转扫海重锁）");
                                        break;
                                    }
                                    // 若本段逃离反而让草/雪占比显著上升（>=+15% 且 >=40%），说明该方向越走越深，立刻终止并转掉头/扫海。
                                    if (cur_inland >= prev_inland_ratio + 0.15 && cur_inland >= 0.40) {
                                        PETIT_DBG_LOG(
                                            ctx, "[PATROL_EVT] inland_escape_abort seg=" + std::to_string(seg_i + 1) +
                                                     " inland=" + std::to_string(static_cast<int>(std::lround(cur_inland * 100.0))) +
                                                     "%（草/雪反增，中止逃离防深入内陆）");
                                        break;
                                    }
                                    prev_inland_ratio = cur_inland;
                                    if (wr == GuardWalkStatus::Stalled || wr == GuardWalkStatus::Pier) {
                                        deflect_rad = (seg_i % 2 == 0) ? 0.96 : -0.96; // ±55° 绕开障碍继续背离草/雪
                                    } else {
                                        deflect_rad = 0.0;
                                    }
                                } else {
                                    break;
                                }
                            }
                        }
                        if (self_healed_to_sea) {
                            continue;
                        }
                        // R54：若草/雪逃离已确认回到低草沙滩或浅滩（returned_to_beach），禁止落入下方 180° 强制掉头
                        // 又把角色拧回内陆草坡，直接交由下方即时复核与平视扫海就地重锁海岸。
                        if (!returned_to_beach) {
                            detail::emit_info(
                                ctx, "视野内彻底无海面（确认误入内陆 oc=" +
                                         std::to_string(static_cast<int>(std::lround(scene.ocean.ocean_ratio * 100.0))) +
                                         "% deep=" +
                                         std::to_string(static_cast<int>(std::lround(scene.raw_deep_ocean_ratio * 100.0))) +
                                         "% tr=" +
                                         std::to_string(static_cast<int>(std::lround(scene.tidal_ratio * 100.0))) +
                                         "% grass=" +
                                         std::to_string(static_cast<int>(std::lround(scene.inland_grass_ratio * 100.0))) +
                                         "% snow=" +
                                         std::to_string(static_cast<int>(std::lround(scene.inland_snow_ratio * 100.0))) +
                                         "%），先 180° 掉头折返再平视找海……");
                            turn_done = do_turn_around(/*force_inland_180=*/true);
                            turn_flipped_side =
                                turn_done && (side != OceanSide::None) &&
                                (pre_inland_side == OceanSide::None || side != pre_inland_side);
                            expected_new_side = side;
                        }
                    }
                    if (ctx.should_stop()) break;
                    // 复核口径与主循环完全一致（同 cfg.use_onnx + extend_ocean_with_surf + HUD 遮罩）：
                    // 一旦 do_turn_around() 已完成有效 180° 翻侧并锁定新侧，严禁后置复核或无约束 scan_360 将 side 静默回弹回原侧。
                    bool found = false;
                    bool post_turn_deep_inland = false;
                    double retreat_prev_grass = 1.0;
                    double post_turn_snow_ratio = 0.0;
                    double post_turn_tidal_ratio = 0.0;
                    if (auto post_turn_cap = ctx.frames->capture();
                        post_turn_cap.ok() && !post_turn_cap.value.empty()) {
                        const ImageView pfv = post_turn_cap.value.view();
                        const CoastalSceneSegment post_turn_sc =
                            segment_coastal_scene(pfv, seg_ai, ctx.mapper, cfg.use_onnx, resolve_patrol_beach_seg(ctx, seg_ai, cfg.use_onnx), false);
                        post_turn_snow_ratio = post_turn_sc.inland_snow_ratio;
                        post_turn_tidal_ratio = post_turn_sc.tidal_ratio;
                        Image post_surf;
                        if (post_turn_sc.ocean.ocean_ratio >= 0.025) {
                            post_surf = extend_ocean_with_surf(
                                pfv, post_turn_sc.ocean.mask_small.view(), post_turn_sc.pier_mask_small.view());
                        }
                        const ImageView post_raw_v =
                            post_surf.empty() ? post_turn_sc.ocean.mask_small.view() : post_surf.view();
                        const Image post_hud =
                            petit::coastal::CoastalContourTracker::apply_mobile_hud_mask(post_raw_v, ctx.mapper);
                        const double post_star_grass = detail::detect_front_star_grass_ratio(
                            pfv, post_hud.view(), post_turn_sc.pier_mask_small.view(),
                            post_turn_sc.tidal_mask_small.view());
                        retreat_prev_grass = std::max(post_turn_sc.inland_grass_ratio, post_star_grass);
                        const bool post_has_ocean =
                            (post_turn_sc.raw_deep_ocean_ratio >= 0.025 ||
                             post_turn_sc.ocean.ocean_ratio >= 0.04 ||
                             post_turn_sc.on_tidal_flat) &&
                            retreat_prev_grass < 0.25;
                        post_turn_deep_inland =
                            (retreat_prev_grass >= 0.18 || post_turn_sc.inland_snow_ratio >= 0.25);
                        if (post_has_ocean) {
                            const OceanSide post_side = detect_ocean_side(post_hud.view());
                            if (turn_flipped_side) {
                                // 保持目标新侧稳定，禁止将刚完成 180° 翻侧的 side 覆写回掉头前原侧。
                                if (post_side != OceanSide::None && post_side != pre_inland_side) {
                                    side = post_side;
                                } else {
                                    side = expected_new_side;
                                }
                            } else if (post_side != OceanSide::None &&
                                       (pre_inland_side == OceanSide::None || post_side == pre_inland_side)) {
                                side = post_side;
                            }
                            found = true;
                            if (turn_flipped_side) {
                                detail::emit_info(ctx, std::string("掉头翻侧复核保持新海侧锁定：海面在") + side_cn(side));
                            }
                        }
                    }
                    if (!found && turn_done && post_turn_deep_inland && !ctx.should_stop()) {
                        // 已完成实打实 180° 掉头且仍身处内陆草地：沿新正前方分段试探折返走出星草/干沙滩
                        //（配碰撞停步与草地递减监控，见真海立即重锁海岸线）。
                        detail::emit_info(ctx, "180° 折返后沿新正前方试探走出内陆草地返岸……");
                        for (int seg_i = 0; seg_i < 2 && !ctx.should_stop(); ++seg_i) {
                            const double seg_s = std::min(1.8, std::max(0.0, deadline - ctx.clock->now_s()));
                            if (seg_s <= 0.15) break;
                            const auto wr = walk_coastal_guarded(
                                ctx, stick, nav, -VirtualJoystick::kPi * 0.5, seg_s,
                                OceanSide::None, coast_track_offset,
                                /*stop_on_ocean=*/true, /*stop_on_front_ocean=*/true,
                                /*stop_on_shore_lane=*/false, /*stop_if_ocean_lost=*/false,
                                0.075, 0.12, 3, nullptr, /*stop_on_pier=*/true, seg_ai,
                                /*require_deep_ocean_stop=*/true);
                            if (wr == GuardWalkStatus::Stopped) break;
                            if (auto rc = ctx.frames->capture(); rc.ok() && !rc.value.empty()) {
                                const ImageView rfv = rc.value.view();
                                const CoastalSceneSegment rsc =
                                    segment_coastal_scene(rfv, seg_ai, ctx.mapper, cfg.use_onnx, resolve_patrol_beach_seg(ctx, seg_ai, cfg.use_onnx), false);
                                const ImageView r_deep = rsc.raw_deep_mask_small.empty()
                                                             ? rsc.ocean.mask_small.view()
                                                             : rsc.raw_deep_mask_small.view();
                                const Image r_ext = extend_ocean_with_surf(rfv, r_deep, rsc.pier_mask_small.view());
                                const Image r_deep_hud =
                                    petit::coastal::CoastalContourTracker::apply_mobile_hud_mask(r_deep, ctx.mapper);
                                const Image r_ext_hud =
                                    petit::coastal::CoastalContourTracker::apply_mobile_hud_mask(r_ext.view(), ctx.mapper);
                                const ScanLockOceanValidity rv = evaluate_scan_lock_ocean_validity(
                                    r_deep_hud.view(), r_ext_hud.view(),
                                    rsc.raw_deep_ocean_ratio, rsc.ocean.ocean_ratio,
                                    rsc.on_tidal_flat, rsc.tidal_ratio,
                                    rsc.beach_sand_ratio, rsc.inland_grass_ratio, rsc.inland_snow_ratio,
                                    /*deep_confirm_min=*/0.040, /*allow_seg_ratio_boost=*/true);
                                if (rv.valid && rv.confirmed_side != OceanSide::None) {
                                    side = (turn_flipped_side && pre_inland_side != OceanSide::None &&
                                            rv.confirmed_side == pre_inland_side)
                                               ? expected_new_side
                                               : rv.confirmed_side;
                                    found = true;
                                    detail::emit_info(ctx, std::string("180° 折返走出内陆重锁海岸：海面在") + side_cn(side));
                                    break;
                                }
                                if (wr == GuardWalkStatus::Stalled || wr == GuardWalkStatus::Pier) {
                                    break;
                                }
                                const double cur_star_g = detail::detect_front_star_grass_ratio(
                                    rfv, r_ext_hud.view(), rsc.pier_mask_small.view(), rsc.tidal_mask_small.view());
                                const double cur_g = std::max(rsc.inland_grass_ratio, cur_star_g);
                                const bool grass_dropped = (cur_g + 0.06 <= retreat_prev_grass);
                                const bool reached_sand = (rsc.beach_sand_ratio >= 0.35 && cur_g < 0.30);
                                retreat_prev_grass = std::min(retreat_prev_grass, cur_g);
                                if (!grass_dropped && !reached_sand) {
                                    break;
                                }
                            } else {
                                break;
                            }
                        }
                    }
                    const double inland_now_t = ctx.clock->now_s();
                    const bool recent_inland_uturn = (inland_now_t - last_inland_uturn_t) <= 25.0;
                    last_inland_uturn_t = inland_now_t;
                    // R105：严禁在仍见浅滩 (tidal>=12%) 或草/雪未深陷 (<48%) 时误触发耗时 70s 的拜访回家复位！
                    // 仅当真正深陷内陆草/雪 (>=48%) 且完全无浅滩时才执行拜访复位；否则交由下方直接扫海重锁（2s 恢复）。
                    if (!found && post_turn_tidal_ratio < 0.12 &&
                        (retreat_prev_grass >= 0.48 || post_turn_snow_ratio >= 0.48)) {
                        const auto vr = try_coastal_visit_reset("误入内陆草地自动回码头复位", /*reset_no_catch_after=*/false);
                        if (vr == CoastalVisitResetOutcome::RecoveredToCoast) {
                            lost_coast_streak = 0;
                            prev_frame = {};
                            continue;
                        }
                        if (vr == CoastalVisitResetOutcome::GoalReached || vr == CoastalVisitResetOutcome::Stopped) {
                            break;
                        }
                    }
                    if (!found && turn_flipped_side && !post_turn_deep_inland && !recent_inland_uturn) {
                        // 首次 180° 翻侧且未深陷草/雪内陆：先沿新正前方试探走出盲区 1.2s（见海即停），再交回主循环，
                        // 彻底杜绝站在同一沙丘盲区里反复 180° 原地打转。
                        side = expected_new_side;
                        const double step_s = std::min(1.2, std::max(0.0, deadline - ctx.clock->now_s()));
                        if (step_s > 0.15 && !ctx.should_stop()) {
                            (void)walk_coastal_guarded(
                                ctx, stick, nav, -VirtualJoystick::kPi * 0.5, step_s,
                                side, coast_track_offset,
                                /*stop_on_ocean=*/true, /*stop_on_front_ocean=*/true,
                                /*stop_on_shore_lane=*/false, /*stop_if_ocean_lost=*/false,
                                0.06, 0.10, 3, nullptr, /*stop_on_pier=*/true, seg_ai);
                        }
                        found = true;
                        detail::emit_info(ctx, std::string("掉头翻侧后沿新方向探步 1.2s 脱出盲区并信任新海侧锁定：海面在") + side_cn(side));
                    }
                    if (!found) {
                        const OceanSide pre_beach_rescan_side =
                            turn_flipped_side ? expected_new_side
                                              : ((side != OceanSide::None) ? side : last_known_side);
                        OceanSide scan_side = pre_beach_rescan_side;
                        const double scan_dir_hint =
                            (pre_beach_rescan_side == OceanSide::Left)
                                ? -1.0
                                : ((pre_beach_rescan_side == OceanSide::Right) ? 1.0 : 0.0);
                        found = scan_360_in_place(ctx, stick, nav, deadline, /*raised=*/true, scan_side,
                                                  coast_track_offset, seg_ai, /*require_turn=*/false,
                                                  /*deep_confirm_min=*/0.025, nullptr, /*max_sweep_s=*/4.2,
                                                  /*force_scan_sign=*/scan_dir_hint);
                        if (found) {
                            if (turn_flipped_side && pre_inland_side != OceanSide::None &&
                                scan_side == pre_inland_side) {
                                side = expected_new_side;
                            } else if (!turn_flipped_side && pre_beach_rescan_side != OceanSide::None &&
                                       scan_side != OceanSide::None && scan_side != pre_beach_rescan_side &&
                                       !ctx.should_stop()) {
                                // R128: 未触发 180° 掉头（如 inland_escape_beach 退回滩面就地扫海）时，
                                // 若扫海锁到相反海侧，立即经海面回正 180° 保持原巡逻方向，杜绝隐蔽反向折返。
                                const double eff_dpp = stick.effective_deg_per_camera_px720(nav.calibrated_deg_per_camera_px());
                                const double half_px = std::clamp(180.0 / std::max(0.10, eff_dpp), 620.0, 960.0);
                                const double flip_sign = (scan_side == OceanSide::Left) ? -1.0 : 1.0;
                                constexpr int kFlipSegs = 4;
                                for (int fi = 0; fi < kFlipSegs && !ctx.should_stop(); ++fi) {
                                    const double seg_dx = flip_sign * (half_px / static_cast<double>(kFlipSegs));
                                    if (stick.drag_camera(seg_dx, 0.0, 4, 0.015, false)) {
                                        nav::record_cam_drag_yaw(nav, seg_dx);
                                    }
                                    ctx.clock->sleep_s(0.05);
                                }
                                side = pre_beach_rescan_side;
                                last_known_side = pre_beach_rescan_side;
                                detail::emit_info(ctx, std::string("滩面就地扫海方向与原巡逻侧相反，经海面回正 180° 保持原方向：海面在") + side_cn(side));
                            } else if (scan_side != OceanSide::None) {
                                side = scan_side;
                            }
                        }
                    }
                    if (ctx.should_stop()) break;
                    if (found) coastal_tracker.reset(side);
                    // 回头 + 平视扫海都没找到海岸，才交地图（use_map=false 时严禁开图）。
                    if (!found && use_map_enabled && eff_auto_nav_to_coast && cfg.patrol_minutes >= 0.50 &&
                        run_map_nav_to_coast("掉头折返与平视扫海仍未见海，切换地图寻路返回海边……") !=
                            MapCoastNavOutcome::NotRun) {
                        continue;
                    }
                    last_lost_scan_t = ctx.clock->now_s();
                    lost_coast_streak = 0;
                    low_raw_ocean_ticks = 0;
                    stall_ticks = 0;
                    boulder_streak = 0;
                    prev_frame = {};
                    place_history.clear();
                    place_warned = false;
                    stall_grace_until = ctx.clock->now_s() + 0.8;
                    prev_ahead_x.reset();
                    continue;
                }
                if (completely_inland && use_map_enabled && eff_auto_nav_to_coast && cfg.patrol_minutes >= 0.50 &&
                    run_map_nav_to_coast("周围视野找不到海面，切换地图寻路直接返回海边……") != MapCoastNavOutcome::NotRun) {
                    continue;
                }
                const bool repeat_shallow_loss = (now - last_lost_scan_t) <= 35.0;
                const bool on_open_dry_sand =
                    !scene.on_tidal_flat && scene.beach_sand_ratio >= 0.30 &&
                    scene.inland_grass_ratio < 0.08 && scene.inland_snow_ratio < 0.12;
                const double scan_deep_min =
                    (scene.on_tidal_flat || scene.tidal_ratio >= 0.35)
                        ? 0.10
                        : (on_open_dry_sand ? 0.025 : 0.045);
                const OceanSide pre_scan_side = (side != OceanSide::None) ? side : last_known_side;
                bool locked = false;
                if (repeat_shallow_loss) {
                    detail::emit_info(ctx, "短时再次丢海（疑似困在绿色浅沙滩），切平视视角左右扫海寻找真海面……");
                    locked = scan_360_in_place(ctx, stick, nav, deadline, /*raised=*/true, side,
                                               coast_track_offset, seg_ai, /*require_turn=*/false,
                                               scan_deep_min);
                    last_raised_scan_t = ctx.clock->now_s();
                } else {
                    detail::emit_info(ctx, "连续 3 拍视野无海面，切平视视角快速扫海重新寻海……");
                    locked = scan_360_in_place(ctx, stick, nav, deadline, /*raised=*/true, side,
                                               coast_track_offset, seg_ai, /*require_turn=*/false,
                                               scan_deep_min);
                    last_raised_scan_t = ctx.clock->now_s();
                }
                last_lost_scan_t = ctx.clock->now_s();
                if (ctx.should_stop()) break;
                if (locked) {
                    // R127: 丢海平视扫海若把海侧翻成与原巡逻方向相反（等价隐蔽错误掉头），
                    // 立即经海面回正 180° 恢复原巡逻方向，防止在同一段海岸线来回折返。
                    if (pre_scan_side != OceanSide::None && side != OceanSide::None &&
                        side != pre_scan_side && !ctx.should_stop()) {
                        const double eff_dpp = stick.effective_deg_per_camera_px720(nav.calibrated_deg_per_camera_px());
                        const double half_px = std::clamp(180.0 / std::max(0.10, eff_dpp), 620.0, 960.0);
                        const double flip_sign = (side == OceanSide::Left) ? -1.0 : 1.0;
                        constexpr int kFlipSegs = 4;
                        for (int fi = 0; fi < kFlipSegs && !ctx.should_stop(); ++fi) {
                            const double seg_dx = flip_sign * (half_px / static_cast<double>(kFlipSegs));
                            if (stick.drag_camera(seg_dx, 0.0, 4, 0.015, false)) {
                                nav::record_cam_drag_yaw(nav, seg_dx);
                            }
                            ctx.clock->sleep_s(0.05);
                        }
                        side = pre_scan_side;
                        last_known_side = pre_scan_side;
                        detail::emit_info(ctx, std::string("平视扫海方向与原巡逻侧相反，经海面回正 180° 保持原方向：海面在") + side_cn(side));
                    }
                    coastal_tracker.reset(side);
                    if (!scene.on_tidal_flat && side != OceanSide::None && !ctx.should_stop()) {
                        (void)return_seaward_after_bypass(ctx, stick, nav, side, coast_track_offset, 3.8, seg_ai,
                                                          /*target_max_ocean_dist_px=*/70.0);
                    }
                    lost_coast_streak = 0;
                    low_raw_ocean_ticks = 0;
                    glide_until = -1e9;
                    stall_ticks = 0;
                    boulder_streak = 0;
                    place_history.clear();
                    place_warned = false;
                    stall_grace_until = ctx.clock->now_s() + 2.0;
                    prev_ahead_x.reset();
                    prev_frame = {};
                    detail::emit_info(ctx, std::string("丢海平视扫海重新锁定海岸并切入浅滩/水线：海面在") + side_cn(side));
                    if (nav.active()) nav_trk.reset(ctx.clock->now_s());
                    continue;
                }
                // 局部平视扫海仍未找到海面 -> 立即调用地图寻路返海！无论是否完全抵岸，只要执行过地图寻路就立刻重抓新帧。
                if (run_map_nav_to_coast("原地平视扫海未见海面，启用地图寻路返回海边……") != MapCoastNavOutcome::NotRun) {
                    continue;
                }
                prev_frame = {};
                if (nav.active()) nav_trk.reset(ctx.clock->now_s());
            }
            if (lost_coast_streak >= 8 &&
                run_map_nav_to_coast("持续丢失海岸线，启用地图寻路返回海边……") != MapCoastNavOutcome::NotRun) {
                continue;
            }
            if (lost_coast_streak >= 14) {
                if (one_way) { res.message = "单程海岸线结束"; break; }
                detail::emit_info(ctx, "连续 14 拍丢失海岸线，执行 S-curve 掉头返回海岸");
                do_turn_around();
                prev_frame = {};
                continue;
            }
        } else {
            lost_coast_streak = 0;
            map_nav_fail_streak = 0;
            glide_until = -1e9;
            prev_ahead_x = coast.ahead_edge_x_720;
            if (bypass_stage == 0 && !out_of_zone) {
                nav_trk.recovery_stalls = 0;
                nav_trk.recovery_cooldown_until = -1e9;
            }
            // 绿色海草浅沙滩主动脱困：按纯深海 raw_deep_ocean_ratio 判定，但当日间青绿可钓海面清晰可见 (ocean_ratio>=0.08 且非潮滩补洞) 时豁免，
            // 彻底杜绝青绿浅滩边走边每 12 拍停步平视 360° 乱转头。
            const bool cyan_ocean_clear = (scene.ocean.ocean_ratio >= 0.08 && !scene.used_tidal_fallback);
            if (!out_of_zone && !cyan_ocean_clear && scene.raw_deep_ocean_ratio < 0.015) {
                ++low_raw_ocean_ticks;
                if (low_raw_ocean_ticks >= 12 && (now - last_raised_scan_t) >= 18.0 &&
                    (deadline - ctx.clock->now_s()) >= 5.0) {
                    low_raw_ocean_ticks = 0;
                    stick.release_move();
                    nav_trk.flush_yaw();
                    const OceanSide pre_shallow_side = (side != OceanSide::None) ? side : last_known_side;
                    detail::emit_info(ctx, "浅沙滩区域深海占比持续偏低，切平视视角左右扫海寻找真海面并贴岸……");
                    const bool locked = scan_360_in_place(ctx, stick, nav, deadline, /*raised=*/true, side, coast_track_offset, seg_ai);
                    last_raised_scan_t = ctx.clock->now_s();
                    last_lost_scan_t = last_raised_scan_t;
                    if (ctx.should_stop()) break;
                    if (locked) {
                        if (pre_shallow_side != OceanSide::None && side != OceanSide::None &&
                            side != pre_shallow_side && !ctx.should_stop()) {
                            const double eff_dpp = stick.effective_deg_per_camera_px720(nav.calibrated_deg_per_camera_px());
                            const double half_px = std::clamp(180.0 / std::max(0.10, eff_dpp), 620.0, 960.0);
                            const double flip_sign = (side == OceanSide::Left) ? -1.0 : 1.0;
                            constexpr int kFlipSegs = 4;
                            for (int fi = 0; fi < kFlipSegs && !ctx.should_stop(); ++fi) {
                                const double seg_dx = flip_sign * (half_px / static_cast<double>(kFlipSegs));
                                if (stick.drag_camera(seg_dx, 0.0, 4, 0.015, false)) {
                                    nav::record_cam_drag_yaw(nav, seg_dx);
                                }
                                ctx.clock->sleep_s(0.05);
                            }
                            side = pre_shallow_side;
                            last_known_side = pre_shallow_side;
                            detail::emit_info(ctx, std::string("浅滩平视扫海方向与原巡逻侧相反，经海面回正 180° 保持原方向：海面在") + side_cn(side));
                        }
                        coastal_tracker.reset(side);
                        shallow_patrol_sec = 0.0;
                        stall_ticks = 0;
                        place_history.clear();
                        place_warned = false;
                        stall_grace_until = ctx.clock->now_s() + 2.0;
                        prev_ahead_x.reset();
                        prev_frame = {};
                        detail::emit_info(ctx, std::string("平视扫海走出浅滩，重新锁定海岸：海面在") + side_cn(side));
                        if (nav.active()) nav_trk.reset(ctx.clock->now_s());
                        continue;
                    }
                    if (run_map_nav_to_coast("浅滩平视未找到开阔深海，切换地图寻路返回海边……") != MapCoastNavOutcome::NotRun) {
                        continue;
                    }
                    prev_frame = {};
                }
            } else {
                low_raw_ocean_ticks = 0;
            }
        }

        if (coast_patrol_use_map_nav && nav.active() && !did_nav_recovery && bypass_stage >= 1 &&
            now >= nav_trk.recovery_cooldown_until) {
            did_nav_recovery = true;
            nav_trk.flush_yaw();
            bool arrived = false;
            if (nav::try_nav_shore_recovery(ctx, stick, nav, cap.value, nav_trk.prev_frame, "coastal_fishing",
                                            nav.is_stalled(), lost_coast_streak >= 6,
                                            /*out_of_zone_only=*/false, nav_trk.recovery_stalls, arrived)) {
                if (arrived) {
                    bypass_stage = 0;
                    stall_ticks = 0;
                    lost_coast_streak = 0;
                    glide_until = -1e9;
                }
                prev_frame = {};
                nav_trk.reset(ctx.clock->now_s());
                continue;
            }
            nav_trk.recovery_cooldown_until = now + 1.0;
        }

        if (nav.active()) nav.publish_state("patrol_coast", std::nullopt, {}, false);

        // 5. 2D 距离场等高线纯追踪转向（针对手机端 1.45x 小视野 + 0.24°/px 高灵敏触控标定 PD 阻尼增益，过零瞬清 EMA 相位滞后防 S 形画龙）。
        // 摇杆幅度恒为 1.0：降速靠原地转向与镜头修正，不靠缩小摇杆偏移度。
        if (now >= glide_until && contour_plan.has_value()) {
            const double raw_b = contour_plan->bearing_deg;
            const bool same_sign_ema =
                smoothed_bearing_deg.has_value() && (raw_b * (*smoothed_bearing_deg) > 0.0) &&
                std::abs(raw_b - *smoothed_bearing_deg) <= 50.0;
            const double eff_b = same_sign_ema ? (0.72 * raw_b + 0.28 * (*smoothed_bearing_deg)) : raw_b;
            prev_raw_bearing_deg = raw_b;
            smoothed_bearing_deg = eff_b;
            const auto st = contour_2d_steer_step(side, eff_b, last_steer_input);
            const double abs_b = std::abs(eff_b);
            const double abs_pb = std::abs(contour_plan->preview_bearing_deg);
            const double seaward_bearing = (side == OceanSide::Left) ? (-eff_b) : eff_b;
            const double seaward_preview =
                (side == OceanSide::Left) ? (-contour_plan->preview_bearing_deg) : contour_plan->preview_bearing_deg;
            const double raw_ocean_dist_px = contour_plan->player_ocean_dist_px;
            // 浅滩上只要 raw>48px 即测算含连通浪花/浅水的真实水线距；
            // 宽海葵湾腹地远离真深水 (raw>=250px || oc<12%) 时立即解除浅滩压制，回退至 raw_ocean_dist_px。
            const double guard_ocean_dist_px =
                (raw_ocean_dist_px > 80.0 || (scene.on_tidal_flat && raw_ocean_dist_px > 48.0))
                    ? compute_surf_aware_shore_dist_px(
                          fv, steer_mask_view, pier_mask.view(), ctx.mapper, raw_ocean_dist_px)
                    : raw_ocean_dist_px;
            const TidalDeepWallGuardDecision pre_tidal_guard = evaluate_tidal_deep_wall_guard(
                scene.on_tidal_flat, raw_ocean_dist_px, guard_ocean_dist_px, coast.ocean_ratio,
                false, false, side);
            const double eff_water_dist = pre_tidal_guard.effective_water_dist_px;
            // 急弯保护策略，兼顾浅滩防打转与高速疾跑防沿切线甩出沙滩：
            // 1) 非疾跑下维持浅滩/内陆缓弯放宽门槛，避免在珊瑚浅滩原地打转；
            // 2) 高速疾跑中若遇大曲率急弯 (>46°) 或向海侧外拐伴随快速外漂/低海面，短暂松杆退疾跑并转正对准水线，
            //    彻底阻止角色以疾跑惯性沿切线滑上干沙滩丢海。
            // R50：浅滩贴深海巡航时，仅真正深海前墙（deep_ahead_water_ratio >= 0.42）才视为水墙，
            // 浅水走廊不提前触发 pivot，改由行进中连续平滑 slew_camera 吃掉弯道。
            const bool wading_open_tidal =
                stick.is_multitouch() && scene.on_tidal_flat &&
                (coast.ahead_corridor_water_ratio < 0.36 || deep_ahead_water_ratio < 0.42);
            const bool open_inland_bend =
                stick.is_multitouch() && !st.turning_seaward &&
                coast.ahead_corridor_water_ratio < 0.18 && coast.feet_water_ratio < 0.18;
            const double pivot_bearing_thr =
                stick.is_multitouch()
                    ? (wading_open_tidal ? 94.0 : 86.0)
                    : (wading_open_tidal ? 82.0 : (open_inland_bend ? 76.0 : 54.0));
            const bool same_sign_curve = (eff_b * contour_plan->preview_bearing_deg) > 0.0;
            // 多指贴海侧滑模式：常规弯道（< 82°）全部由行进中连续 slew_camera + 满顶左摇杆吃掉，
            // 仅极端折返急弯（>= 82°）或前方走廊高占比水墙迎面封死才进入 pivot。
            const bool true_sharp_bend =
                stick.is_multitouch()
                    ? ((same_sign_curve && abs_b >= 82.0 && abs_pb >= 68.0) ||
                       (coast.ahead_corridor_water_ratio >= 0.64 && abs_b >= 78.0))
                    : (same_sign_curve &&
                       ((!wading_open_tidal && abs_b >= 38.0 && abs_pb >= 38.0) ||
                        (seaward_bearing >= 42.0 && seaward_preview >= 34.0 &&
                         (eff_water_dist >= 135.0 || coast.ocean_ratio < 0.14)) ||
                        (wading_open_tidal && seaward_bearing >= 48.0 && seaward_preview >= 42.0 &&
                         eff_water_dist >= 180.0)));
            const bool sprint_curve_guard =
                stick.is_multitouch() && sprint_state.last_visual_sprinting && true_sharp_bend;
            // 侧滑防内陆假折返：当视野海面已偏少（oc < 28%）且前方无水墙（aw < 22%）时，
            // 向陆侧大偏角多为浅滩边缘等高线噪声，禁止停步 pivot 断疾跑或继续往陆地甩镜，交由海面闭环拉回。
            const bool suppress_inland_low_ocean_pivot =
                stick.is_multitouch() &&
                !st.turning_seaward &&
                (coast.ocean_ratio < 0.28) &&
                (coast.ahead_corridor_water_ratio < 0.22);
            const bool pure_yaw_patrol_active =
                pier_tuning.pure_yaw_steer_enabled && stick.is_multitouch() && side != OceanSide::None;
            // R68：纯视角+固定侧顶角模式下彻底禁用常规巡海 force_pivot，杜绝停步原地甩镜打转。
            const bool force_pivot =
                !pure_yaw_patrol_active &&
                !suppress_inland_low_ocean_pivot &&
                (sprint_curve_guard ||
                 (st.need_pivot &&
                  (!stick.is_multitouch() || abs_b > pivot_bearing_thr ||
                   (!wading_open_tidal && abs_b > 76.0 && coast.ahead_corridor_water_ratio >= 0.52))));
            if (force_pivot) {
                beach_guard_streak = 0;
                prev_raw_ocean_dist_px.reset();
                // 多指高速滚弯（Rolling Pivot）：不因踩水或正常海侧偏角松开左摇杆，
                // 只要无木码头/巨石/深度内陆草地（>=12%）且前方水墙未彻底封死（<72%）、弯角 <96°，
                // 全程保持左摇杆满顶不断触、疾跑不断档，靠高速 slew_camera 顺弯侧滑。
                const bool pier_block_roll =
                    pier_signal_valid &&
                    (s3_dec.pier_in_no_go_zone || feet_on_real_pier ||
                     (pier_state.ahead_px >= 22000 && pier_state.blocking_center));
                const bool boulder_block_roll = (close_boulder_sec >= 0.35) || massive_boulder_face;
                const bool rolling_pivot =
                    stick.is_multitouch() &&
                    !pier_block_roll && !boulder_block_roll &&
                    (turn_in_place_ticks < 8);
                bool roll_spr_fired = false;
                if (rolling_pivot) {
                    constexpr double kRollFwd = -VirtualJoystick::kPi * 0.5;
                    double roll_offset = 0.0;
                    // R65：纯视角转向模式下滚弯同样锁定左摇杆正前 0°，仅由右手镜头转向顺弯，杜绝蟹行打转。
                    if (!pure_yaw_patrol_active && side != OceanSide::None) {
                        double roll_sea_rad = 0.24;
                        if (scene.inland_grass_ratio >= 0.04 || scene.inland_snow_ratio >= 0.06 || coast.ocean_ratio < 0.24) {
                            roll_sea_rad = 0.58;
                        } else if (deep_ahead_water_ratio < 0.42) {
                            roll_sea_rad = 0.46;
                        }
                        roll_offset = (side == OceanSide::Left) ? -roll_sea_rad : roll_sea_rad;
                    }
                    const double roll_angle = kRollFwd + roll_offset;
                    CruiseControlOptions roll_opts{};
                    roll_opts.enforce_outer_ring = true;
                    roll_opts.min_outer_ratio =
                        cfg.effective_continuous_sprint() ? kSprintMinOuterRatio : VirtualJoystick::kMinOuterRingRatio;
                    roll_opts.sprint_requested = cfg.effective_continuous_sprint();
                    stick.set_motion_intent("coastal_cruise");
                    if (observed_cruise([&]() { return stick.drive_cruise(roll_angle, 1.0, roll_opts); })) {
                        commanded_walk = true;
                        walk_angle = roll_angle;
                        walk_mag = 1.0;
                        bool roll_vis_spr = false;
                        const bool allow_roll_sprint =
                            !route_recast.active() && stall_ticks == 0 && coastal_fish_confirm_streak == 0 &&
                            coast.ahead_corridor_water_ratio < 0.78;
                        update_continuous_sprint(fv, allow_roll_sprint, /*pier_early_warning_now=*/false,
                                                 roll_vis_spr, roll_spr_fired);
                    }
                } else {
                    stick.set_motion_intent("sharp_turn_pivot");
                    if (!stick.is_multitouch()) {
                        stick.release_camera(TouchReleaseReason::SharpTurn);
                    }
                    stick.release_move(TouchReleaseReason::SharpTurn);
                    sync_sprint_rearm_on_stick_drop();
                    commanded_walk = false;
                }
                double pivot_dx = 0.0;
                if (st.dx != 0) {
                    const double pivot_gain = sprint_curve_guard ? 0.92 : 0.90;
                    const double pivot_cap =
                        stick.is_multitouch()
                            ? (rolling_pivot ? std::clamp(abs_b * 0.82, 44.0, 72.0)
                                             : std::clamp(abs_b * 0.90, 52.0, 96.0))
                            : 210.0;
                    double req_pivot_dx = std::clamp(std::round(static_cast<double>(st.dx) * pivot_gain), -pivot_cap, pivot_cap);
                    // 反号回摆阻尼：若与上一拍转向反号且间隔在 2.8s 内，衰减步幅 0.55x 防止 ±60° 过冲乒乓。
                    const int req_sign = (req_pivot_dx > 0.0) ? 1 : -1;
                    if (last_pivot_sign != 0 && req_sign != last_pivot_sign && (now - last_pivot_t) <= 2.8) {
                        req_pivot_dx = std::round(req_pivot_dx * 0.55);
                    }
                    // R45：前方正对大片深海/水墙时（aw>=38% 或 deep_ahead>=30%），严禁因切线角跨越 ±180°
                    // 出现负号（如 +115° -> -141°）把 turning_seaward 置真而向深海反拉 -112px 造成反号乒乓！
                    const bool hard_ahead_water_wall =
                        (coast.ahead_corridor_water_ratio >= 0.38 || deep_ahead_water_ratio >= 0.30);
                    const bool inland_terrain_seen =
                        (scene.inland_grass_ratio >= 0.10 || scene.inland_snow_ratio >= 0.18);
                    if (stick.is_multitouch() && side != OceanSide::None && hard_ahead_water_wall &&
                        !inland_terrain_seen) {
                        const double away_sign = (side == OceanSide::Left) ? 1.0 : -1.0;
                        const double wall_turn_cap = (coast.ocean_ratio < 0.25) ? 28.0 : 34.0;
                        if (req_pivot_dx * away_sign <= 0.0) {
                            req_pivot_dx = away_sign * 30.0;
                        } else {
                            req_pivot_dx = std::clamp(req_pivot_dx, -wall_turn_cap, wall_turn_cap);
                        }
                    } else if (!st.turning_seaward) {
                        if (stick.is_multitouch() && side != OceanSide::None) {
                            const bool has_ahead_water_wall =
                                (coast.ahead_corridor_water_ratio >= 0.25 || deep_ahead_water_ratio >= 0.20);
                            if (has_ahead_water_wall && !inland_terrain_seen) {
                                const double wall_turn_cap = (coast.ocean_ratio < 0.25) ? 36.0 : 44.0;
                                req_pivot_dx = std::clamp(req_pivot_dx, -wall_turn_cap, wall_turn_cap);
                            } else if (inland_terrain_seen && coast.ocean_ratio < 0.34) {
                                req_pivot_dx = (side == OceanSide::Left) ? -42.0 : 42.0;
                            } else {
                                req_pivot_dx = 0.0;
                            }
                        } else if (inland_terrain_seen && coast.ocean_ratio < 0.25) {
                            req_pivot_dx = 0.0;
                        } else if (coast.ocean_ratio < 0.20) {
                            req_pivot_dx = std::clamp(req_pivot_dx, -14.0, 14.0);
                        } else if (coast.ocean_ratio < 0.30 || scene.inland_grass_ratio >= 0.08 ||
                                   scene.inland_snow_ratio >= 0.10) {
                            req_pivot_dx = std::clamp(req_pivot_dx, -24.0, 24.0);
                        } else if (coast.ahead_corridor_water_ratio < 0.38 &&
                                   std::abs(turn_in_place_yaw_accum_dx) >= 180.0) {
                            req_pivot_dx = std::clamp(req_pivot_dx, -32.0, 32.0);
                        }
                    }
                    if (stick.is_multitouch()) {
                        if (roll_spr_fired) {
                            // 滚弯本拍刚触发右屏疾跑点按，跳过同拍右屏转镜拖拽以消除三指触控抢占。
                        } else {
                            CameraSlewConfig pivot_slew_cfg{};
                            pivot_slew_cfg.max_yaw_rate_px720_s = rolling_pivot ? 780.0 : 1020.0;
                            pivot_slew_cfg.max_yaw_accel_px720_s2 = 4200.0;
                            const auto slew = stick.slew_camera(req_pivot_dx, 0.0, /*keep_contact_held=*/true, pivot_slew_cfg);
                            if (slew.ok && std::abs(slew.applied_dx_720) > 0.5) {
                                pivot_dx = slew.applied_dx_720;
                                if (nav.active()) nav_trk.pending_cam_dx += pivot_dx;
                            }
                        }
                    } else if (stick.drag_camera(req_pivot_dx, 0.0, 4, 0.014, false)) {
                        pivot_dx = req_pivot_dx;
                        if (nav.active()) nav_trk.pending_cam_dx += pivot_dx;
                    }
                }
                ++turn_in_place_ticks;
                turn_in_place_yaw_accum_dx += pivot_dx;
                if (std::abs(pivot_dx) >= 10.0) {
                    const int cur_sign = (pivot_dx > 0.0) ? 1 : -1;
                    if (last_pivot_sign != 0 && cur_sign != last_pivot_sign) {
                        ++pivot_sign_flips;
                    }
                    last_pivot_sign = cur_sign;
                    last_pivot_t = now;
                }
                if (turn_in_place_ticks == 1 || (turn_in_place_ticks % 3 == 0)) {
                    PETIT_DBG_LOG(
                        ctx, "[PATROL_EVT] pivot tick=" + std::to_string(turn_in_place_ticks) +
                                 " side=" + (side == OceanSide::Left ? "L" : "R") +
                                 " roll=" + std::to_string(rolling_pivot ? 1 : 0) +
                                 " b=" + std::to_string(static_cast<int>(std::lround(eff_b))) +
                                 "° pb=" + std::to_string(static_cast<int>(std::lround(contour_plan->preview_bearing_deg))) +
                                 "° aw=" + std::to_string(static_cast<int>(std::lround(coast.ahead_corridor_water_ratio * 100.0))) +
                                 "% spr_g=" + std::to_string(sprint_curve_guard ? 1 : 0) +
                                 " app=" + std::to_string(static_cast<int>(std::lround(pivot_dx))) +
                                 "px accum=" + std::to_string(static_cast<int>(std::lround(turn_in_place_yaw_accum_dx))) + "px");
                }
                // 适配手机低灵敏度 (~24°/拍)：向海侧外折急弯原地转满 6 拍 (~135°) 后主动向海探步 1.15s 贴回出弯岸线！
                if (turn_in_place_ticks == 6 && st.turning_seaward &&
                    coast.ocean_ratio >= 0.03 && coast.front_ocean_ratio < 0.25 && !ctx.should_stop()) {
                    const auto step_res = walk_coastal_guarded(
                        ctx, stick, nav, -VirtualJoystick::kPi * 0.5, 1.15, side, coast_track_offset,
                        /*stop_on_ocean=*/false, /*stop_on_front_ocean=*/true,
                        /*stop_on_shore_lane=*/false, /*stop_if_ocean_lost=*/false,
                        0.06, 0.10, 3, nullptr, false, seg_ai);
                    if (step_res == GuardWalkStatus::Stopped) break;
                    if (step_res == GuardWalkStatus::Ocean || step_res == GuardWalkStatus::Done) {
                        turn_in_place_ticks = 0;
                        turn_in_place_yaw_accum_dx = 0.0;
                        smoothed_bearing_deg.reset();
                        cruise_yaw_ctrl.reset();
                        prev_frame = {};
                        continue;
                    }
                    if (step_res == GuardWalkStatus::Stalled) {
                        if (std::abs(turn_in_place_yaw_accum_dx) >= 15.0 && !ctx.should_stop()) {
                            if (stick.drag_camera(-turn_in_place_yaw_accum_dx, 0.0, 5, 0.014, false)) {
                                nav::record_cam_drag_yaw(nav, -turn_in_place_yaw_accum_dx);
                            }
                        }
                        turn_in_place_ticks = 0;
                        turn_in_place_yaw_accum_dx = 0.0;
                        const auto p_budget = select_inland_nudge_budget(
                            use_contour_2d, quick_stall_streak, coast.ocean_ratio,
                            walk_time_s, last_inland_nudge_walk_s, coast.ahead_corridor_water_ratio,
                            contour_plan->player_ocean_dist_px);
                        if (!scene.on_tidal_flat && p_budget.max_stages > 0) {
                            last_inland_nudge_walk_s = walk_time_s;
                            ++res.obstacle_bypass_attempts;
                            const int cleared = try_inland_bypass_with_recovery(
                                ctx, stick, nav, side, coast_track_offset, p_budget.max_stages,
                                p_budget.min_ocean_ratio, seg_ai, cfg.effective_continuous_sprint(),
                                /*avoid_pier=*/(pier_state.total_px >= 3500 || pier_state.in_no_go_zone));
                            if (cleared > 0) {
                                ++res.obstacle_bypasses;
                                bypass_stage = cleared;
                                contour_bump_boost_until = ctx.clock->now_s() + 3.5;
                                stall_ticks = 0;
                                lost_coast_streak = 0;
                                glide_until = -1e9;
                                prev_ahead_x.reset();
                                prev_frame = {};
                                continue;
                            }
                        }
                        if (one_way) { res.message = "单程到达内凹湾或礁石死角"; break; }
                        detail::emit_info(ctx, "向海探路遇内凹湾或礁石受阻，执行优雅 S-curve 掉头");
                        do_turn_around();
                        prev_frame = {};
                        continue;
                    }
                }
                // R33：滚弯行进中若前方既无水墙 (aw<22%) 又无卡滞/巨石 (stall==0 && !boulder)，
                // 属于开放海滩/浅滩正常贴海顺弯，严禁因切线抖动反号误触发 180° 掉头把人反弹回码头。
                const bool rolling_open_beach_moving =
                    rolling_pivot && stall_ticks == 0 && !boulder_block_roll &&
                    (coast.ahead_corridor_water_ratio < 0.22);
                const bool pivot_pingpong_bail =
                    !rolling_open_beach_moving &&
                    (pivot_sign_flips >= 2 && turn_in_place_ticks >= 4) &&
                    (!rolling_pivot || stall_ticks > 0 || boulder_block_roll || turn_in_place_ticks >= 6);
                if (pivot_pingpong_bail || turn_in_place_ticks >= 7) {
                    const int bail_ticks = turn_in_place_ticks;
                    const int bail_flips = pivot_sign_flips;
                    turn_in_place_ticks = 0;
                    turn_in_place_yaw_accum_dx = 0.0;
                    pivot_sign_flips = 0;
                    last_pivot_sign = 0;
                    wall_stick_ticks = 0;
                    if ((rolling_open_beach_moving || (scene.on_tidal_flat && coast.ahead_corridor_water_ratio < 0.22)) &&
                        !pivot_pingpong_bail && !ctx.should_stop()) {
                        detail::emit_info(ctx, "开放海滩/浅滩滚弯达上限且无阻挡，保持左摇杆贴海直行跨过折角……");
                        const double keep_ang =
                            -VirtualJoystick::kPi * 0.5 + ((side == OceanSide::Left) ? -0.14 : 0.14);
                        (void)stick.step_move(keep_ang, 1.0, 0.45, /*release_after=*/false);
                        nav::record_kinematic_step(nav, keep_ang, 1.0, 0.45);
                        smoothed_bearing_deg.reset();
                        cruise_yaw_ctrl.reset();
                        prev_frame = {};
                        continue;
                    }
                    if (one_way) { res.message = "单程到达急弯死角"; break; }
                    if (side != OceanSide::None &&
                        (coast.ahead_corridor_water_ratio >= 0.24 || coast.feet_water_ratio >= 0.14) &&
                        corner_slide_streak < 3 && scene.inland_grass_ratio < 0.35 && !ctx.should_stop()) {
                        ++corner_slide_streak;
                        last_corner_slide_t = now;
                        detail::emit_info(
                            ctx, "深海直角原地转向达上限（第 " + std::to_string(corner_slide_streak) +
                                     "/3 次），改为顺向转角 80° 滑出（保持原巡海方向、严禁错误掉头）……");
                        const double turn_seg = (side == OceanSide::Left) ? 170.0 : -170.0;
                        for (int ts = 0; ts < 2 && !ctx.should_stop(); ++ts) {
                            if (stick.drag_camera(turn_seg, 0.0, 4, 0.015, false)) {
                                if (nav.active()) nav_trk.pending_cam_dx += turn_seg;
                            }
                            if (ts == 0) ctx.clock->sleep_s(0.03);
                        }
                        if (!ctx.should_stop()) {
                            const double slide_ang = (side == OceanSide::Left)
                                                         ? (-VirtualJoystick::kPi * 0.5 + 0.25)
                                                         : (-VirtualJoystick::kPi * 0.5 - 0.25);
                            (void)stick.step_move(slide_ang, 0.90, 0.65, /*release_after=*/false);
                            nav::record_kinematic_step(nav, slide_ang, 0.90, 0.65);
                        }
                        smoothed_bearing_deg.reset();
                        cruise_yaw_ctrl.reset();
                        prev_frame = {};
                        continue;
                    }
                    detail::emit_info(
                        ctx, "原地转向" + std::to_string(bail_ticks) + "拍（反号 " +
                                 std::to_string(bail_flips) + " 次）触发急弯/岩壁死角快退脱困，先退步离墙再执行优雅 S-curve 掉头");
                    if (!ctx.should_stop()) {
                        (void)stick.step_move(VirtualJoystick::kPi * 0.5, 0.85, 0.40, /*release_after=*/true);
                        nav::record_kinematic_step(nav, VirtualJoystick::kPi * 0.5, 0.85, 0.40);
                    }
                    do_turn_around();
                    prev_frame = {};
                    continue;
                }
            } else {
                turn_in_place_ticks = 0;
                turn_in_place_yaw_accum_dx = 0.0;
                if ((now - last_pivot_t) > 2.8) {
                    pivot_sign_flips = 0;
                    last_pivot_sign = 0;
                }
                // S3 紧贴海边沙滩守护：接入 BeachGuardGateConfig（165px / 135px / 4 拍 / 12s 冷却）与真死锁门控（>=6s && >=3 次），
                // 中度偏离 127~158px 交由平滑偏航自然拉回，彻底消灭高频回切拉锯与 2.8s 抢跑假死锁掉头。
                const bool dry_sand_beside_shoal =
                    (!scene.on_tidal_flat &&
                     (scene.tidal_ratio >= 0.14 || (scene.tidal_ratio >= 0.05 && scene.raw_deep_ocean_ratio < 0.08)));
                const bool boulder_pressure_recent = (now - last_boulder_pressure_t) <= 3.5;
                const petit::coastal::BeachGuardGateConfig bg_cfg{};
                petit::coastal::BeachGuardGateInput bg_in{};
                bg_in.guard_ocean_dist_px = guard_ocean_dist_px;
                bg_in.dry_sand_beside_shoal = dry_sand_beside_shoal;
                bg_in.inland_boundary_risk = s3_dec.inland_boundary_risk;
                bg_in.inland_grass_ratio = scene.inland_grass_ratio;
                bg_in.inland_snow_ratio = scene.inland_snow_ratio;
                bg_in.contour_bump_boost_active = (now < contour_bump_boost_until);
                bg_in.ocean_ratio = coast.ocean_ratio;
                bg_in.boulder_pressure_recent = boulder_pressure_recent;
                const auto bg_out = petit::coastal::evaluate_beach_guard_gate(bg_cfg, bg_in);
                const bool shoal_far_drift = dry_sand_beside_shoal && bg_out.shoal_far_drift;
                const int beach_guard_need_ticks = bg_cfg.need_ticks;
                const double beach_guard_target_px = dry_sand_beside_shoal ? 68.0 : 75.0;
                const bool pier_ahead =
                    s3_dec.pier_in_no_go_zone || pier_state.detected || pier_early_warning || pier_state.total_px >= 2500;
                const bool boulder_ahead = (close_boulder_sec >= 0.35) || massive_boulder_face;
                const bool on_connected_tidal = scene.on_tidal_flat;
                if (!stick.is_multitouch() && !on_connected_tidal &&
                    bg_out.trigger &&
                    coast.ahead_corridor_water_ratio < 0.20 && !pier_ahead && !boulder_ahead) {
                    std::erase_if(beach_guard_history, [&](const BeachGuardEvent& ev) {
                        return (now - ev.wall_time) > 32.0;
                    });
                    const double since_last_bg =
                        beach_guard_history.empty() ? 0.0 : (now - beach_guard_history.back().wall_time);
                    const bool pinned_repeat_candidate =
                        !beach_guard_history.empty() &&
                        (since_last_bg >= 2.2) &&
                        (boulder_pressure_recent || guard_ocean_dist_px > 180.0 || bg_out.hard_inland_risk);
                    const bool early_loop_recheck =
                        pinned_repeat_candidate ||
                        (!beach_guard_history.empty() &&
                         (since_last_bg >= bg_cfg.deadlock_recheck_min_s) &&
                         (beach_guard_history.size() >= bg_cfg.deadlock_history_min));
                    const int eff_bg_need_ticks = pinned_repeat_candidate ? 2 : beach_guard_need_ticks;
                    if ((now >= beach_guard_cooldown_until || early_loop_recheck) &&
                        ++beach_guard_streak >= eff_bg_need_ticks) {
                        beach_guard_streak = 0;
                        const ShoreFeatures curr_bg_feat = extract_shore_features(fv, steer_mask_view);
                        bool same_spot_revisit = false;
                        for (const auto& ev : beach_guard_history) {
                            const double dt_bg = std::max(1.0, now - ev.wall_time);
                            const ShoreMatchResult sm = match_shore_progress(ev.anchor_feat, curr_bg_feat);
                            if (!sm.matched) continue;
                            const double fwd_px =
                                use_contour_2d ? curved_forward_progress_px(sm.dx_1280, sm.dy_1280, sm.angle_deg)
                                               : sm.dy_1280;
                            if ((fwd_px / dt_bg) <= 28.0) {
                                same_spot_revisit = true;
                                break;
                            }
                        }
                        const bool pinned_same_spot_deadlock =
                            pinned_repeat_candidate && same_spot_revisit && !progress_since_last_bg;
                        const bool beach_guard_deadlock =
                            pinned_same_spot_deadlock ||
                            petit::coastal::beach_guard_deadlock_ready(
                                bg_cfg, since_last_bg, beach_guard_history.size(),
                                same_spot_revisit, progress_since_last_bg);

                        // 仅当真死锁确认（>=6s && >=3 次同点无进展）时才允许越过 12s 冷却。
                        if (now < beach_guard_cooldown_until && !beach_guard_deadlock) {
                            beach_guard_streak = beach_guard_need_ticks - 1;
                        } else {
                            stick.release_move();
                            commanded_walk = false;
                            smoothed_bearing_deg.reset();
                            cruise_yaw_ctrl.reset();
                            prev_raw_bearing_deg.reset();
                            beach_guard_cooldown_until = now + bg_cfg.cooldown_s;
                            if (beach_guard_deadlock && !one_way) {
                                detail::emit_warn(
                                    ctx, "检测到沙滩守护短窗高频回切循环死锁（32s 内第 " +
                                             std::to_string(beach_guard_history.size() + 1) +
                                             " 次，岩壁压境或原地拉锯无净进展），放弃重复回切并执行 S-curve 掉头脱困……");
                                do_turn_around();
                                prev_frame = {};
                                continue;
                            }
                            beach_guard_history.push_back(
                                {now, walk_time_s, guard_ocean_dist_px, boulder_pressure_recent, curr_bg_feat});
                            progress_since_last_bg = false;
                            const double pre_pull_dist_px = guard_ocean_dist_px;
                            if (side != OceanSide::None) {
                                detail::emit_info(
                                    ctx, shoal_far_drift
                                             ? ("当前位于干沙滩（距水线 " +
                                                std::to_string(static_cast<int>(pre_pull_dist_px)) +
                                                "px），主动向海侧走入浅滩贴近钓线……")
                                             : ("离海岸 " +
                                                std::to_string(static_cast<int>(pre_pull_dist_px)) +
                                                "px 已超出沙滩守护范围，先向海侧横移切回水线……"));
                                const bool seaward_ok = return_seaward_after_bypass(
                                    ctx, stick, nav, side, eff_contour_offset, 2.4, seg_ai,
                                    /*target_max_ocean_dist_px=*/beach_guard_target_px);
                                const double yaw_sea_dx = (side == OceanSide::Left) ? -95.0 : 95.0;
                                if (stick.drag_camera(yaw_sea_dx, 0.0, 4, 0.014, /*resume_move=*/false)) {
                                    if (nav.active()) nav::record_cam_drag_yaw(nav, yaw_sea_dx);
                                }
                                if (seaward_ok) {
                                    // 严禁在沙滩守护分支清零 stall_ticks 或 place_history，确保卡死检测始终诚实生效。
                                    prev_frame = {};
                                    if (nav.active()) nav_trk.reset(ctx.clock->now_s());
                                    continue;
                                }
                            }
                            if (run_map_nav_to_coast("沙滩守护：向海直切受阻，启用地图寻路返回海岸……") !=
                                MapCoastNavOutcome::NotRun) {
                                prev_frame = {};
                                continue;
                            }
                            if (!one_way) {
                                detail::emit_info(ctx, "沙滩守护向海回切受阻，执行 S-curve 掉头脱出死角");
                                do_turn_around();
                                prev_frame = {};
                                continue;
                            }
                        }
                    }
                } else {
                    beach_guard_streak = 0;
                }
                // S4 单一执行者持续外圈满推 (>=95% 外圈半径，直行与弧线只更新方向不断触)，疾跑作为独立显式状态控制。
                const double throttle = 1.0;
                const bool pier_any_nearby =
                    pier_ahead || (pier_state.ahead_px >= 5000) || (pier_state.near_feet_px >= 900);
                // 统一以 evaluate_tidal_deep_wall_guard 区分真贴深水空气墙 (raw<=230px, oc>=14%) 与宽海葵滩腹地远离深水 (raw>=250px || oc<12%)：
                // 前者保留 <=84px 禁向海压弯与 <=50px 5° 微向陆保通，后者立即解除浅滩向海压制允许正常向深海收敛。
                const TidalDeepWallGuardDecision tidal_wall_guard = evaluate_tidal_deep_wall_guard(
                    scene.on_tidal_flat, raw_ocean_dist_px, guard_ocean_dist_px, coast.ocean_ratio,
                    pier_any_nearby, boulder_ahead, side);
                const double seaward_carve_guard_px =
                    (scene.on_tidal_flat && !tidal_wall_guard.far_from_deep_ocean) ? 84.0 : 76.0;
                const bool surf_shore_close = tidal_wall_guard.surf_shore_close;
                const bool drifting_outward =
                    prev_raw_ocean_dist_px.has_value() &&
                    (eff_water_dist >= *prev_raw_ocean_dist_px + 10.0) &&
                    (eff_water_dist >= 84.0);
                prev_raw_ocean_dist_px = eff_water_dist;
                const bool pier_first_tick_evade =
                    ((pier_seen_ticks > 0 && now >= pier_bypass_cooldown_until) || pier_cooldown_penetrate) &&
                    (s3_dec.pier_in_no_go_zone || pier_state.detected || pier_cooldown_penetrate) &&
                    side != OceanSide::None;
                const bool use_s3_shore_angle =
                    !pier_any_nearby && !boulder_ahead &&
                    ((s3_dec.should_converge_seaward && !surf_shore_close) || s3_dec.too_close_to_water);
                const bool safe_to_carve_seaward =
                    !pier_any_nearby && !boulder_ahead && !s3_dec.too_close_to_water &&
                    !surf_shore_close &&
                    (side != OceanSide::None) &&
                    (eff_water_dist > seaward_carve_guard_px) &&
                    (coast.feet_water_ratio < 0.16) &&
                    (coast.ahead_corridor_water_ratio < 0.16);
                const bool need_curve_sea_carve =
                    safe_to_carve_seaward &&
                    (seaward_bearing >= 14.0 ||
                     (seaward_preview >= 24.0 && eff_water_dist >= 88.0) ||
                     drifting_outward ||
                     (tidal_wall_guard.far_from_deep_ocean && raw_ocean_dist_px >= 140.0 &&
                      coast.front_ocean_ratio < 0.20));
                constexpr double kFwdAngle = -VirtualJoystick::kPi * 0.5;
                double desired_walk_angle =
                    pier_first_tick_evade
                        ? s3_dec.recommended_move_angle_rad
                        : (use_s3_shore_angle ? s3_dec.recommended_move_angle_rad : kFwdAngle);
                if (!pier_first_tick_evade && need_curve_sea_carve) {
                    // 高速巡海遇向海侧外拐凸弯或外扩漂移时，左摇杆同步向海侧压弯切入（10°..45°），
                    // 与相机偏航双协同紧贴水线，杜绝沿切线滑上干沙滩，同时受真近岸硬保护零顶深水墙。
                    const double drift_term = std::max(0.0, eff_water_dist - 52.0) / 210.0;
                    const double bend_term =
                        std::max(0.0, seaward_bearing - 10.0) * 0.014 +
                        std::max(0.0, seaward_preview - 20.0) * 0.005;
                    const double carve_rad =
                        std::clamp(0.14 + drift_term + bend_term + (drifting_outward ? 0.10 : 0.0), 0.18, 0.78);
                    const double existing_sea_rad =
                        (side == OceanSide::Left) ? (kFwdAngle - desired_walk_angle) : (desired_walk_angle - kFwdAngle);
                    const double eff_sea_rad = std::max(existing_sea_rad, carve_rad);
                    desired_walk_angle =
                        (side == OceanSide::Left) ? (kFwdAngle - eff_sea_rad) : (kFwdAngle + eff_sea_rad);
                }
                const bool tidal_deep_wall_close = tidal_wall_guard.tidal_deep_wall_close;
                if (!pier_first_tick_evade && !s3_dec.too_close_to_water && tidal_deep_wall_close) {
                    // 紧贴海葵浅滩深水落差空气墙 (raw<=230px, oc>=14%, gdist<=50px)：严禁任何向海侧分量，保持直行或 5° 微向陆保通（L/R 严格对称）。
                    const double inland_nudge_rad =
                        (seaward_bearing > 8.0 || raw_ocean_dist_px >= 110.0) ? 0.08726646259971647 : 0.0;
                    desired_walk_angle =
                        (side == OceanSide::Left) ? (kFwdAngle + inland_nudge_rad) : (kFwdAngle - inland_nudge_rad);
                }
                // R29：多指贴海侧滑模式禁用深水凹湾向陆大角蟹行（原 45° 往沙滩外拉），
                // 凹湾顺弯全权交由右手平滑偏航完成，左摇杆始终保持正前或微向海贴着碰撞体侧滑。
                const bool need_deep_bay_carve = !stick.is_multitouch();
                const double bay_inland_carve_rad =
                    (need_deep_bay_carve && !pier_first_tick_evade && !pier_any_nearby && !boulder_ahead)
                        ? detail::compute_deep_bay_inland_carve_rad(side, eff_b, coast.ahead_corridor_water_ratio)
                        : 0.0;
                const bool deep_bay_inland_carve = (std::abs(bay_inland_carve_rad) > 1e-6);
                if (deep_bay_inland_carve) {
                    const double existing_inland_rad =
                        (side == OceanSide::Left) ? (desired_walk_angle - kFwdAngle) : (kFwdAngle - desired_walk_angle);
                    const double eff_inland_rad = std::max(existing_inland_rad, std::abs(bay_inland_carve_rad));
                    desired_walk_angle =
                        (side == OceanSide::Left) ? (kFwdAngle + eff_inland_rad) : (kFwdAngle - eff_inland_rad);
                }
                if (!pier_first_tick_evade && (surf_shore_close || pier_early_warning) && side != OceanSide::None) {
                    // 硬不变量：近岸保护区或前方木码头初露端倪时，绝不允许任何残留向海侧偏角分量（L/R 严格对称）。
                    if (side == OceanSide::Left && desired_walk_angle < kFwdAngle) {
                        desired_walk_angle = kFwdAngle;
                    } else if (side == OceanSide::Right && desired_walk_angle > kFwdAngle) {
                        desired_walk_angle = kFwdAngle;
                    }
                }
                // 平滑连续巡航偏航与贴海碰撞体侧滑控制器：
                // 撤除防踩水向陆推，将视野海面占比（ocean_ratio）与切线/贴边/防怼墙全部融进右手 slew_camera，
                // 左摇杆全程满顶外圈只做 ±3°..±8° 微调贴海侧滑。
                petit::coastal::CoastalCruiseYawInput yaw_in{};
                yaw_in.ocean_side = side;
                yaw_in.bearing_deg = raw_b;
                yaw_in.preview_bearing_deg = contour_plan->preview_bearing_deg;
                yaw_in.target_lane_px = eff_contour_offset;
                yaw_in.eff_water_dist_px =
                    (scene.on_tidal_flat && coast.ocean_ratio < 0.30)
                        ? std::max(eff_water_dist, raw_ocean_dist_px)
                        : eff_water_dist;
                yaw_in.feet_water_ratio = coast.feet_water_ratio;
                yaw_in.ahead_corridor_water_ratio = deep_ahead_water_ratio;
                yaw_in.ocean_ratio =
                    (scene.on_tidal_flat && scene.raw_deep_ocean_ratio > 0.0)
                        ? std::min(coast.ocean_ratio, std::max(scene.raw_deep_ocean_ratio + 0.14, 0.36))
                        : coast.ocean_ratio;
                yaw_in.pier_nearby = pier_any_nearby;
                yaw_in.pier_early_warning = pier_early_warning;
                yaw_in.boulder_ahead = boulder_ahead;
                yaw_in.too_close_to_water = false;
                yaw_in.pier_first_tick_evade = pier_first_tick_evade;
                yaw_in.deep_bay_inland_carve = deep_bay_inland_carve;
                yaw_in.on_tidal_flat = scene.on_tidal_flat;
                yaw_in.dt_s = std::clamp(frame_age_s, 0.05, 0.50);
                yaw_in.safe_walk_angle_rad = desired_walk_angle;
                const auto yaw_out = cruise_yaw_ctrl.step(yaw_in);
                desired_walk_angle = yaw_out.walk_angle_rad;
                // R37：侧边紧顶深海碰撞体（Collider-Hug Rail）——涉浅水直进，恒定 26°..34° (0.45..0.60 rad) 向海斜顶；
                // 离岸干沙/远深海浅滩加压 29°..35.5° (0.50..0.62 rad)；草地/雪坡露头立刻 35°..50° 强行横切回海；
                // 仅纯深海前墙 (>=42%) 才降至 14° (0.24 rad) 贴壁交由右手镜头顺弯。
                const bool heading_into_bay =
                    (side == OceanSide::Left && eff_b > 20.0) ||
                    (side == OceanSide::Right && eff_b < -20.0);
                // R43：冬日雪岛海岸边缘常态含 6%~14% 雪地，严禁在海面充裕 (>=34%) 或前方有水墙 (>=30%) / 正在顺湾时误触 inland_grass_guard
                // （否则会与 pivot 形成 +68px <-> -96px 剧烈拉扯振荡）。
                const bool inland_grass_guard =
                    (side != OceanSide::None) &&
                    (((scene.inland_grass_ratio >= 0.08 || scene.inland_snow_ratio >= 0.16) &&
                      coast.ocean_ratio < 0.34 && coast.ahead_corridor_water_ratio < 0.30 && !heading_into_bay) ||
                     ((scene.inland_grass_ratio >= 0.18 || scene.inland_snow_ratio >= 0.24) &&
                      coast.ocean_ratio < 0.20));
                const double min_ahead_water_ratio =
                    std::min(deep_ahead_water_ratio, coast.ahead_corridor_water_ratio);
                const bool dry_sand_drift_pull =
                    !inland_grass_guard &&
                    !heading_into_bay &&
                    !boulder_ahead &&
                    (side != OceanSide::None) &&
                    (((!scene.on_tidal_flat || scene.raw_deep_ocean_ratio < 0.22) && eff_water_dist >= 80.0) ||
                     (eff_water_dist >= 115.0 && coast.ocean_ratio < 0.42)) &&
                    (min_ahead_water_ratio < 0.32);
                const bool far_inland_pull =
                    !inland_grass_guard &&
                    !heading_into_bay &&
                    !boulder_ahead &&
                    (side != OceanSide::None) &&
                    (min_ahead_water_ratio < 0.28) &&
                    ((!scene.on_tidal_flat && eff_water_dist >= 130.0) || eff_water_dist >= 150.0 ||
                     coast.ocean_ratio < 0.26);
                const bool pier_close_clamp_slide =
                    stick.is_multitouch()
                        ? (pier_signal_valid && (pier_state.ahead_px >= 26000 || feet_on_real_pier))
                        : (pier_signal_valid &&
                           (pier_state.ahead_px >= 14000 || pier_state.in_no_go_zone || feet_on_real_pier));
                if (pure_yaw_patrol_active) {
                    // R129：摇杆严格锁死正前 0° (kFwdAngle)，彻底禁止左右斜顶蟹行与右手镜头打架。
                    // 全部贴边、绕深海直角弯与防进草拉回均由单一高频平滑纯镜头 P/PD 控制器闭环完成。
                    desired_walk_angle = kFwdAngle;
                } else if (!boulder_ahead && side != OceanSide::None && stick.is_multitouch()) {
                    // 多指贴海侧滑全程硬禁止向沙滩/草地外拉（即使远处有码头也不例外），
                    // 仅当近前真码头堵路 (pier_close_clamp_slide) 时把侧滑拉直为 0°，绝不向内陆偏角。
                    if (side == OceanSide::Left && desired_walk_angle > kFwdAngle) {
                        desired_walk_angle = kFwdAngle;
                    } else if (side == OceanSide::Right && desired_walk_angle < kFwdAngle) {
                        desired_walk_angle = kFwdAngle;
                    }
                    double sea_slide_rad = 0.0;
                    if (inland_grass_guard) {
                        sea_slide_rad =
                            (scene.inland_grass_ratio >= 0.10 || scene.inland_snow_ratio >= 0.12)
                                ? 0.88
                                : 0.62;
                    } else if (far_inland_pull) {
                        sea_slide_rad = (coast.ocean_ratio < 0.20) ? 0.68 : 0.52;
                    } else if (dry_sand_drift_pull) {
                        const double dry_extra = std::clamp((eff_water_dist - 80.0) * 0.0020, 0.0, 0.12);
                        sea_slide_rad = std::clamp(0.50 + dry_extra, 0.50, 0.62);
                    } else if (!pier_close_clamp_slide) {
                        if (deep_ahead_water_ratio < 0.42) {
                            if (scene.on_tidal_flat && guard_ocean_dist_px <= 75.0 &&
                                scene.raw_deep_ocean_ratio >= 0.18) {
                                // R124：已在浅滩紧贴深海边 (gdist<=75px) 时禁止大角度猛拐入深水引发打转，仅保留 8° 轻贴水线前进。
                                sea_slide_rad = 0.14;
                            } else {
                                const double dist_extra =
                                    std::clamp((eff_water_dist - 40.0) * 0.0020, 0.0, 0.12);
                                const double oc_extra =
                                    (coast.ocean_ratio < 0.30)
                                        ? std::clamp((0.30 - coast.ocean_ratio) * 0.55, 0.0, 0.12)
                                        : 0.0;
                                sea_slide_rad = std::clamp(0.24 + std::max(dist_extra, oc_extra), 0.24, 0.40);
                            }
                        } else {
                            // 纯深海凹湾前墙保留 10° (0.18 rad) 贴壁不离墙，转弯全权交给右手镜头。
                            sea_slide_rad = 0.18;
                        }
                    }
                    if (sea_slide_rad > 0.0) {
                        const double slide_angle =
                            (side == OceanSide::Left) ? (kFwdAngle - sea_slide_rad) : (kFwdAngle + sea_slide_rad);
                        if ((side == OceanSide::Left && desired_walk_angle > slide_angle) ||
                            (side == OceanSide::Right && desired_walk_angle < slide_angle)) {
                            desired_walk_angle = slide_angle;
                        }
                    }
                } else if (inland_grass_guard) {
                    const double pull_rad =
                        (scene.inland_grass_ratio >= 0.14 || scene.inland_snow_ratio >= 0.16)
                            ? 0.44
                            : 0.38;
                    const double pull_angle =
                        (side == OceanSide::Left) ? (kFwdAngle - pull_rad) : (kFwdAngle + pull_rad);
                    if ((side == OceanSide::Left && desired_walk_angle > pull_angle) ||
                        (side == OceanSide::Right && desired_walk_angle < pull_angle)) {
                        desired_walk_angle = pull_angle;
                    }
                } else if (far_inland_pull) {
                    const double pull_rad = (coast.ocean_ratio < 0.16) ? 0.36 : 0.22;
                    const double pull_angle =
                        (side == OceanSide::Left) ? (kFwdAngle - pull_rad) : (kFwdAngle + pull_rad);
                    if ((side == OceanSide::Left && desired_walk_angle > pull_angle) ||
                        (side == OceanSide::Right && desired_walk_angle < pull_angle)) {
                        desired_walk_angle = pull_angle;
                    }
                }
                if (!pier_first_tick_evade && !inland_grass_guard &&
                    pier_close_clamp_slide &&
                    side != OceanSide::None) {
                    if (side == OceanSide::Left && desired_walk_angle < kFwdAngle) {
                        desired_walk_angle = kFwdAngle;
                    } else if (side == OceanSide::Right && desired_walk_angle > kFwdAngle) {
                        desired_walk_angle = kFwdAngle;
                    }
                }
                // R32：多指贴海模式彻底关闭 pier_auto_pre_steer（严禁以躲码头名义向内陆草地拉杆）。
                bool pier_auto_pre_steer = false;
                const bool pier_front_approach =
                    !stick.is_multitouch() &&
                    pier_signal_valid &&
                    ((pier_state.ahead_px >= 16000) || feet_on_real_pier);
                const bool pier_y_in_corridor =
                    (pier_state.pier_bottom_y_720.value_or(0.0) >= 240.0) &&
                    (pier_state.pier_top_y_720.value_or(999.0) < 430.0);
                if (!pier_first_tick_evade && side != OceanSide::None &&
                    pier_front_approach && pier_y_in_corridor &&
                    (coast.ocean_ratio >= 0.12 || pier_state.ahead_px >= 16000 || feet_on_real_pier)) {
                    double pier_clr_px = 999.0;
                    if (side == OceanSide::Left && pier_state.pier_right_x_720.has_value()) {
                        pier_clr_px = 640.0 - *pier_state.pier_right_x_720;
                    } else if (side == OceanSide::Right && pier_state.pier_left_x_720.has_value()) {
                        pier_clr_px = *pier_state.pier_left_x_720 - 640.0;
                    }
                    const bool pier_encroaching_corridor =
                        ((pier_clr_px >= -200.0) && (pier_clr_px < 95.0)) || feet_on_real_pier;
                    if (pier_encroaching_corridor) {
                        pier_auto_pre_steer = true;
                        const double eff_clr = std::clamp(pier_clr_px, -120.0, 95.0);
                        const double evade_rad =
                            std::clamp(0.18 + (95.0 - eff_clr) * 0.0006, 0.18, 0.30);
                        const double evade_angle =
                            (side == OceanSide::Left) ? (kFwdAngle + evade_rad) : (kFwdAngle - evade_rad);
                        if ((side == OceanSide::Left && desired_walk_angle < evade_angle) ||
                            (side == OceanSide::Right && desired_walk_angle > evade_angle)) {
                            desired_walk_angle = evade_angle;
                        }
                        PETIT_DBG_LOG(
                            ctx, std::string("[PATROL_EVT] pier_pre_steer side=") +
                                     (side == OceanSide::Left ? "L" : "R") +
                                     " clr=" + std::to_string(static_cast<int>(std::lround(pier_clr_px))) + "px" +
                                     " ahead=" + std::to_string(pier_state.ahead_px / 1000) + "k" +
                                     " walk=" + std::to_string(static_cast<int>(std::lround((desired_walk_angle - kFwdAngle) * 180.0 / VirtualJoystick::kPi))) + "°" +
                                     " 海面视野占比=" + std::to_string(static_cast<int>(std::lround(coast.ocean_ratio * 100.0))) + "%");
                    }
                }
                // R29：多指贴海侧滑全程严禁松开左摇杆停步（零 pier_brake / slowdown 断触），
                // 仅单指模式保留原有松杆刹车。
                constexpr double kReleaseRepressDwellS = 0.060;
                const bool outer_held_pre = stick.is_move_outer_ring_held(kSprintMinOuterRatio);
                const bool vis_sprinting_now_pre = frame_sprint_ring_lit && outer_held_pre;
                const bool sprinting_or_dark_tap_pre =
                    vis_sprinting_now_pre ||
                    (cfg.effective_continuous_sprint() && sprint_state.fired_in_current_hold && outer_held_pre);
                if (!stick.is_multitouch() && pier_first_tick_evade && sprinting_or_dark_tap_pre && stick.is_move_held()) {
                    stick.release_move(TouchReleaseReason::Interact);
                    sync_sprint_rearm_on_stick_drop();
                    last_pier_brake_t = now;
                    if (!ctx.should_stop()) {
                        ctx.clock->sleep_s(kReleaseRepressDwellS);
                    }
                }
                const bool sprint_ocean_ok =
                    (coast.ocean_ratio >= 0.04) || scene.on_tidal_flat;
                const bool pier_close_for_sprint =
                    pier_signal_valid &&
                    (pier_state.in_no_go_zone || feet_on_real_pier ||
                     ((pier_state.ahead_px >= 16000 || pier_state.side_front_px >= 12000) && pier_auto_pre_steer));
                const bool pier_high_risk_brake =
                    pier_state.in_no_go_zone || feet_on_real_pier ||
                    (pier_state.ahead_px >= 22000 && pier_auto_pre_steer);
                const bool pier_early_brake =
                    !stick.is_multitouch() &&
                    pier_early_warning && pier_high_risk_brake &&
                    sprinting_or_dark_tap_pre && stick.is_move_held() &&
                    !pier_first_tick_evade && ((now - last_pier_brake_t) >= 0.45);
                const bool boulder_close_for_sprint =
                    (close_boulder_sec >= 0.25) || massive_boulder_face;
                const bool smart_need_slowdown =
                    !stick.is_multitouch() &&
                    cfg.effective_smart_sprint() && vis_sprinting_now_pre && stick.is_move_held() &&
                    !pier_first_tick_evade && ((now - last_smart_slowdown_t) >= 2.50) &&
                    (pier_close_for_sprint || boulder_close_for_sprint);
                if (pier_early_brake || smart_need_slowdown) {
                    PETIT_DBG_LOG(
                        ctx, std::string("[PATROL_EVT] slowdown reason=") +
                                 (pier_early_brake ? "pier_brake"
                                  : pier_close_for_sprint ? "pier_near"
                                                          : "boulder") +
                                 " b=" + std::to_string(static_cast<int>(std::lround(eff_b))) +
                                 "° pb=" + std::to_string(static_cast<int>(std::lround(contour_plan->preview_bearing_deg))) +
                                 "° dist=" + std::to_string(static_cast<int>(std::lround(raw_ocean_dist_px))) + "px" +
                                 " 海面视野占比=" + std::to_string(static_cast<int>(std::lround(coast.ocean_ratio * 100.0))) + "%");
                    stick.release_move(pier_early_brake ? TouchReleaseReason::Interact : TouchReleaseReason::SharpTurn);
                    sync_sprint_rearm_on_stick_drop();
                    if (pier_early_brake) {
                        last_pier_brake_t = now;
                    }
                    last_smart_slowdown_t = now;
                    if (!ctx.should_stop()) {
                        ctx.clock->sleep_s(kReleaseRepressDwellS);
                    }
                }
                const bool sprint_curve_ok =
                    (coast.ahead_corridor_water_ratio < 0.60) || ((abs_b <= 115.0) && (abs_pb <= 115.0));
                const double sprint_max_aw = 0.78;
                const bool allow_sprint_now =
                    !pure_yaw_patrol_active &&
                    !route_recast.active() && !pier_close_for_sprint &&
                    !boulder_close_for_sprint &&
                    stall_ticks == 0 && coastal_fish_confirm_streak == 0 && sprint_ocean_ok &&
                    coast.ahead_corridor_water_ratio < sprint_max_aw && sprint_curve_ok;
                CruiseControlOptions cruise_opts{};
                cruise_opts.enforce_outer_ring = true;
                cruise_opts.min_outer_ratio =
                    (!pure_yaw_patrol_active && cfg.effective_continuous_sprint())
                        ? kSprintMinOuterRatio
                        : VirtualJoystick::kMinOuterRingRatio;
                cruise_opts.sprint_requested =
                    !pure_yaw_patrol_active && cfg.effective_continuous_sprint() &&
                    sprint_state.last_visual_sprinting && !pier_close_for_sprint;
                // R142: 统一连续 P/PD 边缘碰撞贴岸控制器（先于 drive_cruise 求值以支持极端贴脸 90° 深海墙 need_pivot 停步转出）。
                petit::coastal::PureYawEdgePDOutput pure_pd_out{};
                if (pure_yaw_patrol_active) {
                    const double pd_dt_s =
                        (last_pure_yaw_t > 0.0 && now > last_pure_yaw_t)
                            ? std::clamp(now - last_pure_yaw_t, 0.04, 0.50)
                            : 0.10;
                    last_pure_yaw_t = now;
                    petit::coastal::PureYawEdgePDInput pd_in{};
                    pd_in.ocean_side = side;
                    pd_in.contour_bearing_deg = contour_plan->bearing_deg;
                    pd_in.preview_bearing_deg = contour_plan->preview_bearing_deg;
                    pd_in.dist_to_lane_px = contour_plan->dist_to_lane_px;
                    pd_in.raw_deep_ocean_ratio = scene.raw_deep_ocean_ratio;
                    pd_in.tidal_ratio = scene.tidal_ratio;
                    pd_in.raw_ahead_water_ratio =
                        std::min(deep_ahead_water_ratio, coast.ahead_corridor_water_ratio);
                    pd_in.feet_water_ratio = coast.feet_water_ratio;
                    pd_in.ctrl_ocean_dist_px = raw_ocean_dist_px;
                    pd_in.line_bearing_deg = eff_b;
                    pd_in.inland_grass_ratio = scene.inland_grass_ratio;
                    pd_in.inland_snow_ratio = scene.inland_snow_ratio;
                    pd_in.dt_s = pd_dt_s;
                    pure_pd_out = pure_yaw_pd.step(pd_in);
                }
                const bool pure_yaw_wall_pivot =
                    pure_yaw_patrol_active && pure_pd_out.need_pivot && !pier_auto_pre_steer;
                stick.set_motion_intent(
                    pure_yaw_wall_pivot
                        ? "coastal_wall_pivot"
                        : (yaw_out.safety_pass_through ? "shore_converge_cruise" : "coastal_cruise"));
                bool vis_spr = false;
                bool sprint_fired = false;
                bool cruise_ok = true;
                if (pure_yaw_wall_pivot) {
                    // 极端贴脸 90° 深海墙（对齐 PC _contour_2d_steer_step need_pivot）：短暂松开左摇杆原地向陆转出，避免顶墙干磨。
                    if (stick.is_move_held()) {
                        stick.release_move(TouchReleaseReason::SharpTurn);
                    }
                    commanded_walk = false;
                } else {
                    cruise_ok = observed_cruise(
                        [&]() { return stick.drive_cruise(desired_walk_angle, throttle, cruise_opts); });
                    if (cruise_ok) {
                        (void)cruise_fail_guard.note(true);
                        false_lost_gate.reset();
                        commanded_walk = true;
                        walk_angle = desired_walk_angle;
                        walk_mag = throttle;
                        update_continuous_sprint(fv, allow_sprint_now, pier_early_warning, vis_spr, sprint_fired);
                        if (cfg.effective_continuous_sprint() && stick.is_multitouch() &&
                            stick.is_move_outer_ring_held(kSprintMinOuterRatio)) {
                            frame_vis_sprinting_known = true;
                            frame_vis_sprinting = vis_spr;
                        }
                    } else {
                        if (cruise_fail_guard.note(false)) {
                            detail::emit_warn(ctx, "连续 5 拍左摇杆触控注入失败（touch_inject_failed），安全停止巡海防止静默假活");
                            res.ok = false;
                            res.message = "touch_inject_failed";
                            break;
                        }
                        if (!ctx.should_stop()) {
                            ctx.clock->sleep_s(cruise_fail_guard.cfg.retry_wait_s);
                        }
                    }
                }
                double yaw_dx_cmd = std::clamp(yaw_out.yaw_dx_px, -118.0, 118.0);
                if (pure_yaw_patrol_active) {
                    yaw_dx_cmd = pure_pd_out.yaw_dx_px;
                    if (pier_auto_pre_steer && side != OceanSide::None) {
                        // R135：纯镜头模式下发现前方木码头时，禁止向海转镜冲坡道，轻向陆预偏顺利绕过桥口。
                        if (side == OceanSide::Left) {
                            yaw_dx_cmd = std::clamp(std::max(yaw_dx_cmd, 22.0), 0.0, 42.0);
                        } else if (side == OceanSide::Right) {
                            yaw_dx_cmd = std::clamp(std::min(yaw_dx_cmd, -22.0), -42.0, 0.0);
                        }
                    }
                } else if (inland_grass_guard) {
                    // R43 内陆草地/雪坡柔和硬拉回：使用 68px/48px 持续回海，避免 118px/96px 单拍暴力过冲。
                    const double min_sea_yaw = (coast.ocean_ratio < 0.22) ? 68.0 : 48.0;
                    if (side == OceanSide::Left) {
                        yaw_dx_cmd = std::min(yaw_dx_cmd, -min_sea_yaw);
                    } else if (side == OceanSide::Right) {
                        yaw_dx_cmd = std::max(yaw_dx_cmd, min_sea_yaw);
                    }
                } else if (far_inland_pull && (coast.ocean_ratio < 0.30 || eff_water_dist >= 150.0)) {
                    // R42 离岸/低海面柔和归海：避免 ±88px 单拍把海面甩出视野引发 lost_peek 转圈，改用 48px 持续稳态拉回。
                    constexpr double kFastSeaPullYawPx = 48.0;
                    if (side == OceanSide::Left) {
                        yaw_dx_cmd = std::min(yaw_dx_cmd, -kFastSeaPullYawPx);
                    } else if (side == OceanSide::Right) {
                        yaw_dx_cmd = std::max(yaw_dx_cmd, kFastSeaPullYawPx);
                    }
                } else if (dry_sand_drift_pull && side != OceanSide::None) {
                    // R42 干沙外漂柔和镜头跟转 (38px)，稳定拉回水线而不单拍过冲丢海。
                    constexpr double kDrySandFollowYawPx = 38.0;
                    if (side == OceanSide::Left) {
                        yaw_dx_cmd = std::min(yaw_dx_cmd, -kDrySandFollowYawPx);
                    } else if (side == OceanSide::Right) {
                        yaw_dx_cmd = std::max(yaw_dx_cmd, kDrySandFollowYawPx);
                    }
                } else if (pier_auto_pre_steer && side != OceanSide::None) {
                    // 预绕码头期间禁止向海侧转镜把角色带向坡道，放宽向陆限幅至 54px 让视角顺畅转过桥口。
                    if (side == OceanSide::Left && yaw_dx_cmd < 0.0) yaw_dx_cmd = 0.0;
                    if (side == OceanSide::Right && yaw_dx_cmd > 0.0) yaw_dx_cmd = 0.0;
                    yaw_dx_cmd = std::clamp(yaw_dx_cmd, -54.0, 54.0);
                }
                if (!pure_yaw_patrol_active && stick.is_multitouch() && side != OceanSide::None && !pier_auto_pre_steer) {
                    // R48：当离岸已偏远 (dist>=110px) 或海面偏低 (<30%) 且前方无水墙 (aw<36%) 时，
                    // 严禁 heading_into_bay 绕过 0.0 限幅把角色从干沙滩转进内陆草坡。
                    const double max_inland_yaw =
                        (min_ahead_water_ratio >= 0.36)
                            ? 36.0
                            : ((scene.raw_deep_ocean_ratio < 0.20 || coast.ocean_ratio < 0.30 || eff_water_dist >= 110.0)
                                   ? 0.0
                                   : (heading_into_bay ? 32.0 : 24.0));
                    if (side == OceanSide::Left && yaw_dx_cmd > max_inland_yaw) {
                        yaw_dx_cmd = max_inland_yaw;
                    } else if (side == OceanSide::Right && yaw_dx_cmd < -max_inland_yaw) {
                        yaw_dx_cmd = -max_inland_yaw;
                    }
                }
                CameraSlewConfig cruise_slew_cfg{};
                cruise_slew_cfg.max_yaw_rate_px720_s =
                    pure_yaw_patrol_active ? (pure_yaw_wall_pivot ? 720.0 : 600.0) : 950.0;
                cruise_slew_cfg.max_yaw_accel_px720_s2 =
                    pure_yaw_patrol_active ? (pure_yaw_wall_pivot ? 4000.0 : 3400.0) : 5500.0;
                const double yaw_trigger_thresh =
                    pure_yaw_patrol_active ? pure_yaw_pd.config().deadband_px
                                           : cruise_yaw_ctrl.config().keep_dx_threshold_px;
                double applied_yaw_px = 0.0;
                if (stick.is_multitouch()) {
                    if (sprint_fired) {
                        // 本拍刚触发右屏疾跑点按，跳过同拍右屏转镜拖拽以彻底消除三指触控抢占。
                    } else if (std::abs(yaw_dx_cmd) >= yaw_trigger_thresh) {
                        const CameraSlewResult slew =
                            stick.slew_camera(yaw_dx_cmd, 0.0, /*keep_contact_held=*/true, cruise_slew_cfg);
                        if (slew.ok && std::abs(slew.applied_dx_720) > 0.5) {
                            applied_yaw_px = slew.applied_dx_720;
                            if (nav.active()) nav_trk.pending_cam_dx += slew.applied_dx_720;
                            tick_cam_yaw_dx += slew.applied_dx_720;
                        } else if (!slew.ok || (std::abs(yaw_dx_cmd) >= 25.0 && std::abs(slew.applied_dx_720) < std::abs(yaw_dx_cmd) * 0.35)) {
                            PETIT_DBG_LOG(
                                ctx, "[PATROL_EVT] slew_warn ok=" + std::to_string(slew.ok ? 1 : 0) +
                                         " req=" + std::to_string(static_cast<int>(std::lround(yaw_dx_cmd))) +
                                         "px app=" + std::to_string(static_cast<int>(std::lround(slew.applied_dx_720))) +
                                         "px cam=" + std::to_string(stick.is_camera_held() ? 1 : 0));
                        }
                    } else if ((pure_yaw_patrol_active || yaw_out.hold_release) && stick.is_camera_held()) {
                        stick.release_camera(TouchReleaseReason::NormalHold);
                    }
                } else if (std::abs(yaw_dx_cmd) >= 8.0) {
                    const double drag_dx = std::clamp(std::round(yaw_dx_cmd), -210.0, 210.0);
                    if (stick.drag_camera(drag_dx, 0.0, 4, 0.012, true)) {
                        applied_yaw_px = drag_dx;
                        if (nav.active()) nav_trk.pending_cam_dx += drag_dx;
                        tick_cam_yaw_dx += drag_dx;
                    }
                }
                (void)applied_yaw_px;
                PETIT_IF_DEBUG(
                if (cruise_ok && (now - last_patrol_telemetry_log_t) >= 2.0) {
                    last_patrol_telemetry_log_t = now;
                    const double tel_el = std::max(1.0, now - start_t);
                    const int tel_fph = static_cast<int>(std::lround(res.total_catches * 3600.0 / tel_el));
                    const int walk_deg = static_cast<int>(
                        std::lround((desired_walk_angle - kFwdAngle) * 180.0 / VirtualJoystick::kPi));
                    const int yaw_px = static_cast<int>(
                        std::lround(pure_yaw_patrol_active ? yaw_dx_cmd : yaw_out.yaw_dx_px));
                    const int app_yaw_px = static_cast<int>(std::lround(applied_yaw_px));
                    const int sm_b_deg = static_cast<int>(std::lround(yaw_out.smoothed_bearing_deg));
                    const int db_deg = static_cast<int>(std::lround(yaw_out.dist_bias_deg));
                    const int oab_deg = static_cast<int>(std::lround(yaw_out.ocean_area_bias_deg));
                    const int ff_deg = static_cast<int>(std::lround(yaw_out.feedforward_deg));
                    const int fw_pct = static_cast<int>(std::lround(coast.feet_water_ratio * 100.0));
                    const int aw_pct = static_cast<int>(std::lround(coast.ahead_corridor_water_ratio * 100.0));
                    const int mot_x10 = static_cast<int>(std::lround(last_land_mad * 10.0));
                    const int sh_px = static_cast<int>(std::lround(last_land_shift));
                    const bool outer_hold_now = stick.is_move_outer_ring_held(kSprintMinOuterRatio);
                    PETIT_DBG_LOG(
                        ctx, std::string("[PATROL] t=") + std::to_string(static_cast<int>(std::lround(tel_el))) +
                                 "s side=" + (side == OceanSide::Left ? "L" : "R") +
                                 " tidal=" + std::to_string(scene.on_tidal_flat ? 1 : 0) +
                                 " 海面视野占比=" + std::to_string(static_cast<int>(std::lround(coast.ocean_ratio * 100.0))) +
                                 "% oc=" + std::to_string(static_cast<int>(std::lround(coast.ocean_ratio * 100.0))) +
                                 "% deep=" + std::to_string(static_cast<int>(std::lround(scene.raw_deep_ocean_ratio * 100.0))) +
                                 "% tr=" + std::to_string(static_cast<int>(std::lround(scene.tidal_ratio * 100.0))) +
                                 "% dist=" + std::to_string(static_cast<int>(std::lround(raw_ocean_dist_px))) +
                                 "px gdist=" + std::to_string(static_cast<int>(std::lround(guard_ocean_dist_px))) +
                                 "px lane=" + std::to_string(static_cast<int>(std::lround(contour_plan->dist_to_lane_px))) +
                                 "px b=" + std::to_string(static_cast<int>(std::lround(eff_b))) +
                                 "° pb=" + std::to_string(static_cast<int>(std::lround(contour_plan->preview_bearing_deg))) +
                                 "° cfg_spr=" + std::to_string(cfg.effective_continuous_sprint() ? 1 : 0) +
                                 " sm=" + std::string(patrol_sprint_mode_name(cfg.effective_sprint_mode())) +
                                 " vis_spr=" + std::to_string(vis_spr ? 1 : 0) +
                                 " rearm=" + std::to_string(sprint_state.needs_rearm ? 1 : 0) +
                                 " fired=" + std::to_string(sprint_fired ? 1 : 0) +
                                 " taps=" + std::to_string(sprint_state.tap_count) +
                                 " rate=" + std::to_string(tel_fph) + "/h" +
                                 " walk=" + std::to_string(walk_deg) + "° yaw=" + std::to_string(yaw_px) + "px" +
                                 " app=" + std::to_string(app_yaw_px) + "px" +
                                 " sm_b=" + std::to_string(sm_b_deg) + "° db=" + std::to_string(db_deg) +
                                 "° oab=" + std::to_string(oab_deg) + "° ff=" + std::to_string(ff_deg) + "°" +
                                 " urg=" + std::to_string(yaw_out.urgent ? 1 : 0) +
                                 " safe=" + std::to_string(yaw_out.safety_pass_through ? 1 : 0) +
                                 " cam=" + std::to_string(stick.is_camera_held() ? 1 : 0) +
                                 " fw=" + std::to_string(fw_pct) + "% aw=" + std::to_string(aw_pct) + "%" +
                                 " mad=" + std::to_string(mot_x10 / 10) + "." + std::to_string(std::abs(mot_x10) % 10) +
                                 " sh=" + std::to_string(sh_px) + "px" +
                                 " spr_ok=" + std::to_string(allow_sprint_now ? 1 : 0) +
                                 " hold=" + std::to_string(outer_hold_now ? 1 : 0) +
                                 " ut=" + std::to_string(res.turnarounds) +
                                 " by=" + std::to_string(res.obstacle_bypasses));
                }
                );
                // 防卡墙快退脱困：仅在有效陆地样本且已确认非断触（亮黄圈疾跑或已重按过左摇杆）、无近期前向推进且不在浅滩/重按观察窗内，
                // 持续满推但陆地画面几乎零位移（mad<2.2 且 sh<=4px）连续 6 拍，立即后退离墙并掉头，避免贴岩壁/栏杆干磨 6~15s。
                if (cruise_ok && !pier_any_nearby && !scene.on_tidal_flat &&
                    last_land_ok && (vis_sprinting_now_pre || joy_reseated_since_move) &&
                    !place_reseated_since_progress && !last_step_had_fwd_scroll &&
                    (now - last_orb_real_progress_t) > 3.0 && (now - start_t) >= 4.0 &&
                    last_land_mad < 2.2 && last_land_shift <= 4.0) {
                    if (++wall_stick_ticks >= 6 && !one_way && !ctx.should_stop()) {
                        wall_stick_ticks = 0;
                        const bool at_deep_water_corner =
                            side != OceanSide::None &&
                            (deep_ahead_water_ratio >= 0.22 || coast.feet_water_ratio >= 0.14 ||
                             scene.raw_deep_ocean_ratio >= 0.10);
                        if ((now - last_corner_slide_t) > 15.0) {
                            corner_slide_streak = 0;
                        }
                        if (at_deep_water_corner && corner_slide_streak < 3 && scene.inland_grass_ratio < 0.35) {
                            ++corner_slide_streak;
                            last_corner_slide_t = now;
                            detail::emit_info(
                                ctx, "深海直角防卡死：顺向转角 80° 滑出（第 " +
                                         std::to_string(corner_slide_streak) + "/3 次，保持原巡海方向、严禁错误掉头）");
                            stick.release_camera(TouchReleaseReason::SharpTurn);
                            stick.release_move(TouchReleaseReason::SharpTurn);
                            sync_sprint_rearm_on_stick_drop();
                            const double turn_seg = (side == OceanSide::Left) ? 175.0 : -175.0;
                            for (int ts = 0; ts < 2 && !ctx.should_stop(); ++ts) {
                                if (stick.drag_camera(turn_seg, 0.0, 4, 0.015, false)) {
                                    if (nav.active()) nav_trk.pending_cam_dx += turn_seg;
                                }
                                if (ts == 0) ctx.clock->sleep_s(0.03);
                            }
                            if (!ctx.should_stop()) {
                                const double slide_ang = (side == OceanSide::Left)
                                                             ? (-VirtualJoystick::kPi * 0.5 + 0.28)
                                                             : (-VirtualJoystick::kPi * 0.5 - 0.28);
                                (void)walk_coastal_guarded(
                                    ctx, stick, nav, slide_ang, 0.75, side, coast_track_offset,
                                    /*stop_on_ocean=*/false, /*stop_on_front_ocean=*/false,
                                    /*stop_on_shore_lane=*/false, /*stop_if_ocean_lost=*/false,
                                    0.02, 0.14, 3, nullptr, /*stop_on_pier=*/true, seg_ai, false, 0.90, true, true);
                            }
                            stall_ticks = 0;
                            prev_frame = {};
                            continue;
                        }
                        PETIT_DBG_LOG(
                            ctx, "[PATROL_EVT] wall_escape side=" + std::string(side == OceanSide::Left ? "L" : "R") +
                                     " mad=" + std::to_string(static_cast<int>(std::lround(last_land_mad * 10.0)) / 10) +
                                     " sh=" + std::to_string(static_cast<int>(std::lround(last_land_shift))) +
                                     "px -> 后退离墙并执行 S-curve 掉头");
                        stick.release_move(TouchReleaseReason::SharpTurn);
                        sync_sprint_rearm_on_stick_drop();
                        (void)stick.step_move(VirtualJoystick::kPi * 0.5, 0.85, 0.45, /*release_after=*/true);
                        nav::record_kinematic_step(nav, VirtualJoystick::kPi * 0.5, 0.85, 0.45);
                        do_turn_around();
                        prev_frame = {};
                        continue;
                    }
                } else if (last_land_mad >= 6.0 || last_land_shift >= 18.0) {
                    wall_stick_ticks = 0;
                }
            }
            last_steer_input = eff_b;
        } else if (now >= glide_until && coast.steer_err_x_720.has_value()) {
            turn_in_place_ticks = 0;
            const double eff_err = apply_concave_bay_steering(
                side, *coast.steer_err_x_720,
                coast.front_ocean_ratio, coast.ahead_corridor_water_ratio, coast.inward_bend_px);
            const auto st = legacy_1d_steer_step(side, eff_err, last_steer_input);
            const bool force_pivot =
                st.need_pivot &&
                (!stick.is_multitouch() || std::abs(eff_err) > 220.0 || coast.ahead_corridor_water_ratio >= 0.28);
            if (force_pivot) {
                stick.release_camera(TouchReleaseReason::SharpTurn);
                stick.release_move(TouchReleaseReason::SharpTurn);
                sync_sprint_rearm_on_stick_drop();
                commanded_walk = false;
                if (st.dx != 0) {
                    const double p_dx = std::clamp(std::round(static_cast<double>(st.dx) * 1.22), -215.0, 215.0);
                    if (stick.drag_camera(p_dx, 0.0, 4, 0.015, false)) {
                        if (nav.active()) nav_trk.pending_cam_dx += p_dx;
                    }
                }
            } else {
                const bool pier_ahead_1d =
                    s3_dec.pier_in_no_go_zone || pier_state.detected || pier_early_warning || pier_state.total_px >= 2500;
                const bool smart_1d_ok = !cfg.effective_smart_sprint() || (std::abs(eff_err) <= 95.0 && !s3_dec.inland_boundary_risk);
                const bool outer_held_1d = stick.is_move_outer_ring_held(kSprintMinOuterRatio);
                const bool vis_sprinting_now_1d = frame_sprint_ring_lit && outer_held_1d;
                const bool sprinting_or_dark_tap_1d =
                    vis_sprinting_now_1d ||
                    (cfg.effective_continuous_sprint() && sprint_state.fired_in_current_hold && outer_held_1d);
                const bool pier_brake_1d =
                    pier_early_warning && sprinting_or_dark_tap_1d && stick.is_move_held() &&
                    ((now - last_pier_brake_t) >= 0.45);
                const bool smart_slowdown_1d =
                    cfg.effective_smart_sprint() && vis_sprinting_now_1d && stick.is_move_held() &&
                    ((now - last_smart_slowdown_t) >= 2.50) && (!smart_1d_ok || pier_ahead_1d);
                if (pier_brake_1d || smart_slowdown_1d) {
                    stick.release_move(pier_brake_1d ? TouchReleaseReason::Interact : TouchReleaseReason::SharpTurn);
                    sync_sprint_rearm_on_stick_drop();
                    if (pier_brake_1d) {
                        last_pier_brake_t = now;
                    }
                    last_smart_slowdown_t = now;
                    if (!ctx.should_stop()) {
                        ctx.clock->sleep_s(0.060);
                    }
                }
                const bool allow_sprint_1d =
                    !route_recast.active() && !pier_ahead_1d && stall_ticks == 0 && coastal_fish_confirm_streak == 0 &&
                    coast.ocean_ratio >= 0.08 && coast.ahead_corridor_water_ratio < 0.22 && smart_1d_ok;
                CruiseControlOptions cruise_opts{};
                cruise_opts.enforce_outer_ring = true;
                cruise_opts.min_outer_ratio =
                    cfg.effective_continuous_sprint() ? kSprintMinOuterRatio : VirtualJoystick::kMinOuterRingRatio;
                cruise_opts.sprint_requested =
                    cfg.effective_continuous_sprint() && sprint_state.last_visual_sprinting && !pier_early_warning;
                stick.set_motion_intent("legacy_1d_cruise");
                if (observed_cruise([&]() { return stick.drive_cruise(-VirtualJoystick::kPi * 0.5, 1.0, cruise_opts); })) {
                    (void)cruise_fail_guard.note(true);
                    commanded_walk = true;
                    walk_angle = -VirtualJoystick::kPi * 0.5;
                    walk_mag = 1.0;
                    bool vis_spr = false;
                    bool sprint_fired = false;
                    update_continuous_sprint(fv, allow_sprint_1d, pier_early_warning, vis_spr, sprint_fired);
                    if (cfg.effective_continuous_sprint() && stick.is_multitouch() &&
                        stick.is_move_outer_ring_held(kSprintMinOuterRatio)) {
                        frame_vis_sprinting_known = true;
                        frame_vis_sprinting = vis_spr;
                    }
                } else {
                    if (cruise_fail_guard.note(false)) {
                        detail::emit_warn(ctx, "连续 5 拍左摇杆触控注入失败（touch_inject_failed），安全停止巡海防止静默假活");
                        res.ok = false;
                        res.message = "touch_inject_failed";
                        break;
                    }
                    if (!ctx.should_stop()) {
                        ctx.clock->sleep_s(cruise_fail_guard.cfg.retry_wait_s);
                    }
                }
                if (st.dx != 0) {
                    const double smooth_dx =
                        stick.is_multitouch()
                            ? std::clamp(std::round(static_cast<double>(st.dx) * 1.22), -210.0, 210.0)
                            : std::clamp(std::round(static_cast<double>(st.dx) * 1.15), -210.0, 210.0);
                    if (stick.is_multitouch()) {
                        const CameraSlewResult slew =
                            stick.slew_camera(smooth_dx, 0.0, /*keep_contact_held=*/true);
                        if (slew.ok && std::abs(slew.applied_dx_720) > 0.5) {
                            if (nav.active()) nav_trk.pending_cam_dx += slew.applied_dx_720;
                            tick_cam_yaw_dx += slew.applied_dx_720;
                        }
                    } else {
                        if (stick.drag_camera(smooth_dx, 0.0, 4, 0.012, true)) {
                            if (nav.active()) nav_trk.pending_cam_dx += smooth_dx;
                            tick_cam_yaw_dx += smooth_dx;
                        }
                    }
                } else if (stick.is_camera_held()) {
                    stick.release_camera(TouchReleaseReason::NormalHold);
                }
            }
            last_steer_input = eff_err;
        } else if (coast.ocean_ratio >= 0.03 || now < glide_until || (coast_patrol_use_map_nav && nav.active())) {
            turn_in_place_ticks = 0;
            const bool pier_ahead_st =
                s3_dec.pier_in_no_go_zone || pier_state.detected || pier_early_warning || pier_state.total_px >= 2500;
            const bool outer_held_st = stick.is_move_outer_ring_held(kSprintMinOuterRatio);
            const bool vis_sprinting_now_st = frame_sprint_ring_lit && outer_held_st;
            const bool sprinting_or_dark_tap_st =
                vis_sprinting_now_st ||
                (cfg.effective_continuous_sprint() && sprint_state.fired_in_current_hold && outer_held_st);
            if (pier_early_warning && sprinting_or_dark_tap_st && stick.is_move_held() &&
                ((now - last_pier_brake_t) >= 0.45)) {
                stick.release_move(TouchReleaseReason::Interact);
                sync_sprint_rearm_on_stick_drop();
                last_pier_brake_t = now;
                last_smart_slowdown_t = now;
                if (!ctx.should_stop()) {
                    ctx.clock->sleep_s(0.060);
                }
            }
            const bool smart_st_ok = !cfg.effective_smart_sprint() || (s3_dec.sprinting && !s3_dec.inland_boundary_risk);
            const bool allow_sprint_st =
                !route_recast.active() && !pier_ahead_st && stall_ticks == 0 && coastal_fish_confirm_streak == 0 &&
                coast.ocean_ratio >= 0.08 && coast.ahead_corridor_water_ratio < 0.22 && smart_st_ok;
            CruiseControlOptions cruise_opts{};
            cruise_opts.enforce_outer_ring = true;
            cruise_opts.min_outer_ratio =
                cfg.effective_continuous_sprint() ? kSprintMinOuterRatio : VirtualJoystick::kMinOuterRingRatio;
            cruise_opts.sprint_requested =
                cfg.effective_continuous_sprint() && sprint_state.last_visual_sprinting && !pier_early_warning;
            stick.set_motion_intent("straight_cruise");
            if (observed_cruise([&]() { return stick.drive_cruise(-VirtualJoystick::kPi * 0.5, 1.0, cruise_opts); })) {
                (void)cruise_fail_guard.note(true);
                commanded_walk = true;
                walk_angle = -VirtualJoystick::kPi * 0.5;
                walk_mag = 1.0;
                bool vis_spr = false;
                bool sprint_fired = false;
                update_continuous_sprint(fv, allow_sprint_st, pier_early_warning, vis_spr, sprint_fired);
                if (cfg.effective_continuous_sprint() && stick.is_multitouch() &&
                    stick.is_move_outer_ring_held(kSprintMinOuterRatio)) {
                    frame_vis_sprinting_known = true;
                    frame_vis_sprinting = vis_spr;
                }
            } else {
                if (cruise_fail_guard.note(false)) {
                    detail::emit_warn(ctx, "连续 5 拍左摇杆触控注入失败（touch_inject_failed），安全停止巡海防止静默假活");
                    res.ok = false;
                    res.message = "touch_inject_failed";
                    break;
                }
                if (!ctx.should_stop()) {
                    ctx.clock->sleep_s(cruise_fail_guard.cfg.retry_wait_s);
                }
            }
        } else {
            // 已在海岸纯视觉模式下视野彻底无海面且不在过桥短滑期内：原地保持松杆，绝不盲走冲入内陆。
            stick.release_camera(TouchReleaseReason::StaleFrame);
            stick.release_move(TouchReleaseReason::StaleFrame);
            sync_sprint_rearm_on_stick_drop();
            commanded_walk = false;
        }

        // 6. 双层防卡死检测 + 起步摇杆空圈自愈（已从 stall_grace_until 解耦）：
        //    - 起步/巡航全期视觉左摇杆空圈检测：一旦持指 >=0.25s 仍为空圈，立即补 calibrate_from_frame 并重按自愈；
        //      连续 2 次重按仍空圈时经 should_skip_stall_turn_after_reseat_fail 防止把触控/HUD 异常误转为原地掉头；
        //    - 主层：抗旋转/抗侧滑 4-DOF 陆地地标里程计 place_history；
        //    - 兜底层：0.40s 短时屏蔽摇杆陆地帧差。
        bool trigger_stall = false;
        const bool vis_sprinting_now =
            commanded_walk && ctx.mapper != nullptr &&
            (frame_vis_sprinting_known ? frame_vis_sprinting : detect_is_sprinting(fv, *ctx.mapper));
        bool joy_vis_idle = false;
        if (commanded_walk && stick.is_multitouch() && stick.is_move_held() && ctx.mapper != nullptr) {
            const double held_since = stick.move_full_outer_since_s();
            const double hold_age_s = (held_since >= 0.0) ? std::max(0.0, now - held_since) : 0.40;
            const bool fast_moving_now =
                last_land_ok && (last_land_shift >= 16.0 || last_land_mad >= 10.0);
            const bool raw_joy_idle =
                !vis_sprinting_now &&
                !fast_moving_now &&
                (hold_age_s >= 0.25) &&
                VirtualJoystick::is_hud_joystick_idle(fv, *ctx.mapper, stick.calibrated_center());
            joy_vis_idle = petit::coastal::should_reseat_idle_joystick(hold_age_s, raw_joy_idle, vis_sprinting_now);
            if (joy_vis_idle) {
                const int required_idle_ticks = (hold_age_s >= 0.45 && !fast_moving_now) ? 1 : 2;
                if (++idle_joy_streak >= required_idle_ticks && now >= idle_joy_cooldown_until) {
                    idle_joy_streak = 0;
                    if (idle_joy_reseat_streak < 2) {
                        detail::emit_warn(ctx, "检测到左摇杆视觉呈空圈未推起，立即抬镜指、重校准圆心并重按左摇杆自愈……");
                        stick.release_camera(TouchReleaseReason::Interact);
                        stick.release_move(TouchReleaseReason::Interact);
                        (void)dismiss_photo_mode_if_open(ctx, fv, &stick);
                        bool recal_ok = stick.calibrate_from_frame(fv);
                        if (ctx.frames && !ctx.should_stop()) {
                            if (auto rc = ctx.frames->capture(); rc.ok() && !rc.value.empty()) {
                                (void)dismiss_photo_mode_if_open(ctx, rc.value.view(), &stick);
                                recal_ok = stick.calibrate_from_frame(rc.value.view()) || recal_ok;
                            }
                        }
                        (void)recal_ok;
                        (void)stick.reseat(walk_angle, walk_mag > 0.0 ? walk_mag : 1.0, 0.08);
                        sync_sprint_rearm_on_stick_drop();
                        ++idle_joy_reseat_streak;
                        idle_joy_cooldown_until = ctx.clock->now_s() + 1.0;
                        prev_frame = cap.value.clone();
                        last_motion_t = ctx.clock->now_s();
                        walk_yaw_accum_dx = 0.0;
                        tick_cam_yaw_dx = 0.0;
                        prev_frame_refreshed_this_tick = true;
                    } else {
                        ++consecutive_idle_reseat_fails;
                        const bool recal_ok = stick.calibrate_from_frame(fv);
                        if (now < stall_grace_until &&
                            petit::coastal::should_skip_stall_turn_after_reseat_fail(idle_joy_reseat_streak, recal_ok)) {
                            detail::emit_warn(ctx, "起步观察期内连续 2 次左摇杆空圈重按仍未推起（第 " +
                                                       std::to_string(consecutive_idle_reseat_fails) +
                                                       " 轮，圆心已校准），跳过误触发原地掉头并延后复核……");
                            idle_joy_reseat_streak = 0;
                            idle_joy_cooldown_until = ctx.clock->now_s() + 2.0;
                        } else {
                            detail::emit_warn(ctx, "连续 2 次左摇杆空圈重按仍未恢复推进，强制触发绕障/掉头脱困……");
                            idle_joy_reseat_streak = 0;
                            unconfirmed_walk_s = 0.0;
                            unconfirmed_post_reseat_s = 0.0;
                            unconfirmed_reseated = false;
                            trigger_stall = true;
                        }
                    }
                }
            } else {
                idle_joy_streak = 0;
                if (hold_age_s >= 0.35) {
                    idle_joy_reseat_streak = 0;
                    consecutive_idle_reseat_fails = 0;
                }
            }
        } else {
            idle_joy_streak = 0;
        }

        if (now < stall_grace_until) {
            if (place_history.size() > 1) {
                place_history.erase(place_history.begin(), place_history.end() - 1);
            }
            place_warned = false;
            last_place_sample_walk = walk_time_s;
            stall_ticks = 0;
            joy_zero_shift_ticks = 0;
            joy_reseated_since_move = false;
            place_reseated_since_progress = false;
            place_reseat_wall_t = -1e9;
            post_reseat_fwd_count = 0;
            unconfirmed_walk_s = 0.0;
            unconfirmed_post_reseat_s = 0.0;
            unconfirmed_reseated = false;
            last_step_had_fwd_scroll = false;
            last_orb_real_progress_t = -1e9;
            if (!prev_frame_refreshed_this_tick) {
                prev_frame = cap.value.clone();
                last_motion_t = now;
                walk_yaw_accum_dx = tick_cam_yaw_dx;
            } else {
                walk_yaw_accum_dx += tick_cam_yaw_dx;
            }
        } else {

            const bool boulder_blocking_front =
                b3d.detected ||
                (b3d.area_px_720 >= 22000 && b3d.center_rock >= 0.20) ||
                (b3d.area_px_720 >= 28000 && b3d.left_walkable < 0.18 && b3d.right_walkable < 0.18 &&
                 b3d.v_span >= 36.0) ||
                ((now - last_boulder_pressure_t) <= 6.5);

            const bool place_near_a4_alert =
                (last_confirmed_fwd_progress_t > 0.0 && (now - last_confirmed_fwd_progress_t) >= 4.5);
            const double place_sample_walk_gap = place_near_a4_alert ? 0.40 : 0.55;
            const double place_sample_wall_gap = place_near_a4_alert ? 0.55 : 0.85;
            if (!trigger_stall && commanded_walk &&
                (place_history.empty() || (walk_time_s - last_place_sample_walk) >= place_sample_walk_gap ||
                 (now - place_history.back().wall_time) >= place_sample_wall_gap)) {
                ShoreFeatures curr_feat = extract_shore_features(fv, steer_mask_view);
                bool found_stagnant = false;
                bool found_real_progress = false;
                bool strong_recent_progress = false;
                double stag_dt = 0.0;
                double stag_wall_dt = 0.0;
                double stag_fwd_px = 0.0;
                ShoreMatchResult stag_m{};
                for (const auto& old_s : place_history) {
                    const double dt_w = walk_time_s - old_s.walk_time;
                    const double dt_wall = now - old_s.wall_time;
                    if (dt_w < 1.5 && dt_wall < 2.2) continue;
                    if (dt_w > 7.5 || dt_wall > 9.5) continue;
                    const ShoreMatchResult sm = match_shore_progress(old_s.feat, curr_feat);
                    if (!sm.matched) continue;
                    const double fwd_px =
                        use_contour_2d ? curved_forward_progress_px(sm.dx_1280, sm.dy_1280, sm.angle_deg)
                                       : sm.dy_1280;
                    // 抬升墙钟权重至 0.80 并同步记录真实墙钟 stag_wall_dt，杜绝 0.55 系数把 6s A.4 墙钟红线迟滞至 11.4s。
                    const double eff_dt = std::max(0.6, std::max(dt_w, 0.80 * dt_wall));
                    const double rate = fwd_px / eff_dt;
                    const double foot_travel = std::hypot(sm.dx_1280, sm.dy_1280);
                    const double foot_speed = foot_travel / eff_dt;
                    if (detail::is_oblique_foot_travel_progress(
                            boulder_blocking_front, sm.inliers, sm.dx_1280, sm.dy_1280, eff_dt)) {
                        found_real_progress = true;
                        // 急弯斜向高速地面实移 (>=42px/s) 同等视为近期强推进，避免同拍短窗口弧线抵消误置 found_stagnant。
                        if (dt_wall <= 4.0 && foot_speed >= 42.0) {
                            strong_recent_progress = true;
                        }
                    } else if (rate <= 24.0) {
                        const bool likely_scroll_wrap =
                            (last_confirmed_fwd_progress_t > 0.0) &&
                            (((now - last_confirmed_fwd_progress_t) <= 1.2 &&
                              (sm.dy_1280 < -60.0 ||
                               (dt_wall >= 3.5 && last_step_had_fwd_scroll && last_land_shift >= 48.0))) ||
                             ((now - last_confirmed_fwd_progress_t) <= 2.5 && sm.dy_1280 <= -20.0 &&
                              last_step_had_fwd_scroll && last_land_shift >= 24.0));
                        if (!found_stagnant && !likely_scroll_wrap) {
                            found_stagnant = true;
                            stag_dt = eff_dt;
                            stag_wall_dt = dt_wall;
                            stag_fwd_px = fwd_px;
                            stag_m = sm;
                        }
                    } else if (rate >= 34.0) {
                        found_real_progress = true;
                        // 近期样本实测高速前向推进 (>=42px/s, inliers>=10) 时，拒绝更早旧帧的周期纹理误匹配假停滞。
                        if (dt_wall <= 4.0 && sm.inliers >= 10 && rate >= 42.0) {
                            strong_recent_progress = true;
                        }
                    }
                }
                if (strong_recent_progress) {
                    found_stagnant = false;
                }
                bool skip_place_push_this_tick = false;
                if (found_stagnant) {
                    const double safe_stag_dt = std::max(0.6, stag_dt);
                    const double safe_wall_dt = std::max(0.6, stag_wall_dt);
                    const double fwd_rate = stag_fwd_px / safe_stag_dt;
                    const double abs_dy_rate = std::abs(stag_m.dy_1280) / safe_stag_dt;
                    const double fwd_wall_rate = stag_fwd_px / safe_wall_dt;
                    const double abs_dy_wall_rate = std::abs(stag_m.dy_1280) / safe_wall_dt;
                    // 速率兜底 + 岩壁加速兜底 + A.4 真实墙钟硬底线：
                    // 直接同时受真实墙钟 stag_wall_dt >= 5.2s 约束（结合低前向净位移 <= 12 px/s），死守 <7.0s 脱困。
                    const bool rate_pinned =
                        (stag_dt >= 3.5 && stag_m.inliers >= 8 && fwd_rate <= 14.0 && abs_dy_rate <= 14.0);
                    const bool boulder_rate_pinned =
                        boulder_blocking_front && (stag_dt >= 2.8) && (stag_m.inliers >= 6) &&
                        (fwd_rate <= 14.0 || abs_dy_rate <= 12.0);
                    const bool a4_hard_floor =
                        (stag_m.inliers >= 6) &&
                        ((stag_dt >= 5.2 && abs_dy_rate <= 12.0) ||
                         (stag_wall_dt >= 5.2 && abs_dy_wall_rate <= 12.0 && fwd_wall_rate <= 14.0));
                    const bool hard_pinned =
                        (stag_m.inliers >= 10 && std::abs(stag_m.dy_1280) <= 14.0 && std::abs(stag_m.dx_1280) <= 20.0) ||
                        (stag_dt >= 2.2 && stag_m.inliers >= 8 &&
                         std::hypot(stag_m.dx_1280, stag_m.dy_1280) <= 44.0) ||
                        rate_pinned || boulder_rate_pinned || a4_hard_floor;
                    PETIT_DBG_LOG(ctx, "[STALL] place_stag dt=" +
                                           std::to_string(static_cast<int>(std::lround(stag_dt * 10.0))) +
                                           "ds wall=" + std::to_string(static_cast<int>(std::lround(stag_wall_dt * 10.0))) +
                                           "ds dy=" + std::to_string(static_cast<int>(std::lround(stag_m.dy_1280))) +
                                           " dx=" + std::to_string(static_cast<int>(std::lround(stag_m.dx_1280))) +
                                           " inliers=" + std::to_string(stag_m.inliers) +
                                           " hard=" + std::to_string(hard_pinned ? 1 : 0) +
                                           " warned=" + std::to_string(place_warned ? 1 : 0) +
                                           " reseated=" + std::to_string(place_reseated_since_progress ? 1 : 0));
                    if (place_warned || hard_pinned) {
                        // 对齐 L6861：持续疾跑开启且黄圈常亮（证明左摇杆未断触）或近 6.5s 存在巨石压力或触发 A.4 硬底线时，
                        // 严禁浪费重按并清空 place_history！
                        // 若无巨石压境且尚未达 A.4 硬底线，首拍先置 place_warned 复核 1 拍 (+0.55s) 防孤立单帧重复纹理误掉头
                        // （并保留首轮沙滩守护回切的复检窗口），确认停滞后立即 0 重按直切绕障/掉头脱困。
                        const bool sprint_proves_stick_alive =
                            vis_sprinting_now && cfg.effective_continuous_sprint();
                        const bool defer_sprint_confirm_or_bg =
                            sprint_proves_stick_alive && !boulder_blocking_front && !a4_hard_floor &&
                            (stag_wall_dt < 5.0) &&
                            (!place_warned ||
                             (!beach_guard_history.empty() &&
                              (now - beach_guard_history.back().wall_time) < 6.2 && stag_dt < 4.5));
                        if (defer_sprint_confirm_or_bg) {
                            place_warned = true;
                        } else if (!place_reseated_since_progress && !boulder_blocking_front &&
                                   !sprint_proves_stick_alive && !a4_hard_floor && stick.is_multitouch()) {
                            // 首次检出开阔滩面原地零推进（且非黄圈疾跑态、前方无巨石阻挡）时优先抬镜头指+校准重按左摇杆自愈。
                            detail::emit_warn(ctx, "视觉地标检出原地零推进，先松开校准并重按左摇杆尝试恢复移动……");
                            stick.release_camera(TouchReleaseReason::Interact);
                            stick.release_move(TouchReleaseReason::Interact);
                            Image reseat_frame;
                            if (ctx.frames && !ctx.should_stop()) {
                                if (auto rc = ctx.frames->capture(); rc.ok() && !rc.value.empty()) {
                                    (void)dismiss_photo_mode_if_open(ctx, rc.value.view(), &stick);
                                    (void)stick.calibrate_from_frame(rc.value.view());
                                    reseat_frame = std::move(rc.value);
                                }
                            }
                            (void)stick.reseat(walk_angle, walk_mag > 0.0 ? walk_mag : 1.0, 0.04);
                            sync_sprint_rearm_on_stick_drop();
                            joy_reseated_since_move = true;
                            place_reseated_since_progress = true;
                            place_reseat_wall_t = ctx.clock->now_s();
                            post_reseat_fwd_count = 0;
                            joy_zero_shift_ticks = 0;
                            place_history.clear();
                            if (!reseat_frame.empty()) {
                                curr_feat = extract_shore_features(reseat_frame.view(), steer_mask_view);
                            }
                            // 立即以重按后的基线帧入队，确保若二次断触可在 <=2.2~4.0s 内快速检出绝不逼近 10s 红线。
                            skip_place_push_this_tick = false;
                            place_warned = false;
                            prev_frame = reseat_frame.empty() ? Image{} : std::move(reseat_frame);
                            last_motion_t = ctx.clock->now_s();
                            walk_yaw_accum_dx = 0.0;
                            tick_cam_yaw_dx = 0.0;
                            prev_frame_refreshed_this_tick = true;
                            last_confirmed_fwd_progress_t = last_motion_t;
                            unconfirmed_walk_s = 0.0;
                            unconfirmed_post_reseat_s = 0.0;
                            unconfirmed_reseated = true;
                        } else {
                            detail::emit_info(
                                ctx, "视觉地标持续未前进（" +
                                         std::to_string(static_cast<int>(std::lround(stag_dt * 10.0)) / 10) + "." +
                                         std::to_string(static_cast<int>(std::lround(stag_dt * 10.0)) % 10) +
                                         "s 内纵向位移 " +
                                         std::to_string(static_cast<int>(std::lround(stag_m.dy_1280))) + "px，横向 " +
                                         std::to_string(static_cast<int>(std::lround(stag_m.dx_1280))) + "px，匹配 " +
                                         std::to_string(stag_m.inliers) + " 点），触发绕障/掉头");
                            joy_reseated_since_move = false;
                            place_reseated_since_progress = false;
                            place_reseat_wall_t = -1e9;
                            post_reseat_fwd_count = 0;
                            unconfirmed_walk_s = 0.0;
                            unconfirmed_post_reseat_s = 0.0;
                            unconfirmed_reseated = false;
                            trigger_stall = true;
                        }
                    } else {
                        place_warned = true;
                    }
                } else if (found_real_progress) {
                    // 仅在真正检出有效前向位移 (>=34px/s) 时才清除 place_warned 与 post_reseat 硬熔断计时，
                    // 严防转屏过渡拍 ORB 未匹配 (!sm.matched) 或拍岸白浪假 mot/shift 无限豁免真实卡滞！
                    place_warned = false;
                    place_reseated_since_progress = false;
                    place_reseat_wall_t = -1e9;
                    post_reseat_fwd_count = 0;
                    progress_since_last_bg = true;
                    last_confirmed_fwd_progress_t = now;
                    last_orb_real_progress_t = now;
                    unconfirmed_walk_s = 0.0;
                    unconfirmed_post_reseat_s = 0.0;
                    unconfirmed_reseated = false;
                }
                // 修复死锁：此前 (!place_history.empty() || !joy_reseated_since_move) 在重按清空 place_history 后
                // 永远不再 push 新采样点，导致斜顶巨石伴随转屏时 4-DOF 里程计永久瘫痪！仅跳过刚 clear 的当前拍。
                if (!trigger_stall && !skip_place_push_this_tick) {
                    place_history.push_back({walk_time_s, now, std::move(curr_feat)});
                    std::erase_if(place_history, [&](const PlaceHistorySample& item) {
                        return (walk_time_s - item.walk_time) > 7.5 || (now - item.wall_time) > 9.5;
                    });
                    last_place_sample_walk = walk_time_s;
                }
            }

            if (!trigger_stall && !prev_frame_refreshed_this_tick && !prev_frame.empty() && (now - last_motion_t) >= 0.40) {
                const double motion_dt = std::clamp(now - last_motion_t, 0.40, 2.0);
                const double mot = coastal_scene_motion(prev_frame.view(), fv, side);
                // 02-01 + 09-H: 传入 &land_ok 区分真实陆地 MAD 与无陆地默认返回值 10.0。
                bool land_ok = false;
                const double land_mad = inland_ground_motion_mad(prev_frame.view(), fv, steer_mask_view, &land_ok);
                const auto [sdx, sdy] = estimate_inland_shift_720(prev_frame.view(), fv, side);
                const double land_shift = std::hypot(sdx, sdy);
                last_scene_motion = mot;
                last_land_shift = land_shift;
                last_land_mad = land_ok ? land_mad : 0.0;
                last_land_ok = land_ok;
                // 09-K: 使用本拍捕获前积累的 walk_yaw_accum_dx 旋转解释 prev_frame -> fv，而非本拍后发的 tick_cam_yaw_dx。
                const double window_yaw_dx = walk_yaw_accum_dx;
                const double deg_per_px = nav.active() ? std::max(0.05, nav.calibration().deg_per_camera_px) : 0.112;
                const detail::PatrolGroundMotionEval gm = detail::evaluate_patrol_ground_motion(
                    commanded_walk, land_ok, land_mad, land_shift, mot, sdx, sdy, window_yaw_dx, deg_per_px);
                walk_yaw_accum_dx = 0.0;
                const bool had_cam_yaw = gm.had_cam_yaw;
                const double thr = coast.has_ahead_coast ? 2.2 : 3.2;
                const bool genuine_fwd_scroll = gm.genuine_fwd_scroll;
                last_step_had_fwd_scroll = genuine_fwd_scroll;
                const bool curved_moving = gm.curved_moving;
                // 确认存在真实纵向推进（而非纯水平偏航、浪花抖动或原地亮暗闪动），供疾跑盲点与无推进看门狗门控使用。
                // 严禁把 vis_sprinting_now 视作前向推进实证（端点 B 顶礁原地踏步时黄圈仍常亮）。
                const bool confirmed_fwd_this_step = gm.confirmed_fwd_this_step;

                // 闭环纯陆地摇杆断触自愈看门狗：
                // 即便海面波浪使 mot>=thr，只要推杆期间纯陆地有效样本 MAD<1.85（或陆地平移=0 且 MAD<2.5），
                // 累计 3 拍 (~1.2s) 立即松杆校准并重按；重按后再观察 2 拍 (~0.8s) 仍零位移则确认真撞墙卡滞转入绕障。
                // 多帧周期条纹防混叠：若隔帧 prev_frame->fv 恰好落入条纹整周期混叠（land_stationary），
                // 用紧邻上一帧 last_tick_frame->fv 复核单步前向滚动 sdy>=8px，确认真实前行时免误判停滞。
                bool strobe_fwd_scroll = false;
                if (gm.land_stationary && !last_tick_frame.empty()) {
                    const auto [sdx1, sdy1] = estimate_inland_shift_720(last_tick_frame.view(), fv, side);
                    strobe_fwd_scroll = (std::abs(sdy1) >= 8.0);
                }
                const bool land_stationary = gm.land_stationary && !strobe_fwd_scroll;
                const bool eff_confirmed_fwd = confirmed_fwd_this_step || strobe_fwd_scroll;

                // 正向停滞证据：仅在确有停滞实证时累计无推进看门狗计时，
                // 1) 杜绝光滑低纹理沙滩/海葵浅滩或高速奔跑导致 shift=(0,0) 且摇杆未呈空圈时被误判为卡死；
                // 2) 严禁用 vis_sprinting_now 屏蔽真停滞，确保端点 B 顶礁常亮黄圈照常被 ORB/陆地静止/看门狗抓出脱困：
                //    - 场景 1（R3 断触空圈站桩）：joy_vis_idle；
                //    - 场景 2（真顶墙/顶岩壁，含 vis_spr=1 顶礁）：land_stationary || mot < thr || place_warned；
                //    - 场景 3（原地摆镜 + 拍岸浪花零推进）：光流实测纯水平平移且无纵向滚动 (|sdx|>=8 && |sdy|<8)。
                const bool pure_horiz_yaw_stall = gm.pure_horiz_yaw_stall;
                const bool positive_stall_evidence =
                    joy_vis_idle || land_stationary || (mot < thr) || place_warned || pure_horiz_yaw_stall;

                // 纯只读推进观测，独立于阶段 G 看门狗且绝不干预任何巡海状态或摇杆控制律。
                route_metrics.observe_movement(
                    !commanded_walk ? MovementEvidence::Idle
                    : confirmed_fwd_this_step ? MovementEvidence::Progress
                    : (positive_stall_evidence && land_stationary && !had_cam_yaw && mot > 0.0)
                        ? MovementEvidence::NoProgress
                        : MovementEvidence::Unknown,
                    fv);

                if (eff_confirmed_fwd) {
                    last_confirmed_fwd_progress_t = now;
                    unconfirmed_walk_s = 0.0;
                    unconfirmed_post_reseat_s = 0.0;
                    unconfirmed_reseated = false;
                    // R20-B：低纹理平滑浅滩重按后，累计 >= 2 拍实测光流推进且无巨石/告警/空圈/静止时解除 4.0s ORB 盲熔断。
                    if (place_reseated_since_progress && place_reseat_wall_t > 0.0 &&
                        now > place_reseat_wall_t) {
                        ++post_reseat_fwd_count;
                        if (detail::should_clear_post_reseat_on_tidal_flow(
                                scene.on_tidal_flat, scene.tidal_ratio, boulder_blocking_front,
                                place_warned, joy_vis_idle, land_stationary,
                                post_reseat_fwd_count, last_confirmed_fwd_progress_t,
                                place_reseat_wall_t)) {
                            place_reseated_since_progress = false;
                            place_reseat_wall_t = -1e9;
                            post_reseat_fwd_count = 0;
                            PETIT_DBG_LOG(ctx, "[STALL] tidal_flat post_reseat cleared by confirmed optical flow");
                        }
                    }
                } else if (commanded_walk) {
                    if (place_reseated_since_progress &&
                        (boulder_blocking_front || joy_vis_idle || land_stationary || place_warned)) {
                        post_reseat_fwd_count = 0;
                    }
                    if (positive_stall_evidence) {
                        if (unconfirmed_reseated) {
                            unconfirmed_post_reseat_s += motion_dt;
                        } else {
                            unconfirmed_walk_s += motion_dt;
                        }
                    } else {
                        // 未观测到正向停滞证据（如低纹理沙滩/高速步进使 shift=(0,0)）：
                        // 重按前平滑衰减避免偶发噪声积攒误杀；重按后观察窗内保持不累加，仅在确认恢复推进时清零。
                        if (!unconfirmed_reseated) {
                            unconfirmed_walk_s = std::max(0.0, unconfirmed_walk_s - 0.5 * motion_dt);
                        }
                    }
                }

                if (land_stationary && !(place_reseated_since_progress && scene.on_tidal_flat)) {
                    ++joy_zero_shift_ticks;
                    if (joy_zero_shift_ticks >= 3) {
                        joy_zero_shift_ticks = 0;
                        if (!joy_reseated_since_move) {
                            detail::emit_warn(
                                ctx, "检测到连续推杆 1.2s 陆地零位移，疑似左摇杆断触丢失，立即松开校准并重按摇杆……");
                            stick.release_camera(TouchReleaseReason::Interact);
                            stick.release_move(TouchReleaseReason::Interact);
                            Image refreshed;
                            if (ctx.frames && !ctx.should_stop()) {
                                if (auto rc = ctx.frames->capture(); rc.ok() && !rc.value.empty()) {
                                    (void)dismiss_photo_mode_if_open(ctx, rc.value.view(), &stick);
                                    (void)stick.calibrate_from_frame(rc.value.view());
                                    refreshed = std::move(rc.value);
                                }
                            }
                            (void)stick.reseat(walk_angle, walk_mag > 0.0 ? walk_mag : 1.0, 0.06);
                            sync_sprint_rearm_on_stick_drop();
                            joy_reseated_since_move = true;
                            joy_zero_shift_ticks = 1; // 若实为撞墙，再过 2 拍 (~0.8s) 立即确认卡死并绕障/掉头（与下方 stall_ticks=2 一致）
                            stall_ticks = 2;
                            prev_frame = refreshed.empty() ? cap.value.clone() : std::move(refreshed);
                            last_motion_t = ctx.clock->now_s();
                            walk_yaw_accum_dx = 0.0;
                            tick_cam_yaw_dx = 0.0;
                            // 02-03: 标记本拍已重按并刷新 prev_frame，禁止同拍穿入下方看门狗/帧差停滞及旧 cap 覆写，同时保留循环末 nav_trk.end_tick。
                            prev_frame_refreshed_this_tick = true;
                            last_confirmed_fwd_progress_t = last_motion_t;
                            unconfirmed_walk_s = 0.0;
                            unconfirmed_post_reseat_s = 0.0;
                            unconfirmed_reseated = true;
                        } else {
                            joy_reseated_since_move = false;
                            unconfirmed_walk_s = 0.0;
                            unconfirmed_post_reseat_s = 0.0;
                            unconfirmed_reseated = false;
                            trigger_stall = true;
                        }
                    }
                } else if (confirmed_fwd_this_step) {
                    joy_zero_shift_ticks = 0;
                    joy_reseated_since_move = false;
                }

                // 无推进兜底看门狗（仅在存在正向停滞证据时生效，严禁因 vis_sprinting_now 吞掉真顶墙停滞）：
                // - 若非黄圈疾跑，首次累计 >=3.2s 正向停滞先抬镜重按左摇杆 1 次并开启独立 2.0s 观察窗，
                //   独立观察窗内仍累计 >=2.0s 正向停滞（总计 5.2s，含 1.5s 宽限仍严格 <8s）则强制脱困；
                // - 若黄圈疾跑常亮（已证明左摇杆未断触）却累计 >=3.2s 正向停滞，说明正脸顶障，直接触发绕障/掉头脱困。
                if (!trigger_stall && !prev_frame_refreshed_this_tick && commanded_walk && positive_stall_evidence) {
                    if (!unconfirmed_reseated && unconfirmed_walk_s >= 3.2) {
                        if (vis_sprinting_now) {
                            detail::emit_warn(
                                ctx, "黄圈疾跑态累计 3.2s 检出正向停滞（摇杆未断触，疑似顶礁/岩壁），强制触发绕障/掉头脱困……");
                            unconfirmed_walk_s = 0.0;
                            unconfirmed_post_reseat_s = 0.0;
                            unconfirmed_reseated = false;
                            joy_reseated_since_move = false;
                            trigger_stall = true;
                        } else if (stick.is_multitouch()) {
                            detail::emit_warn(
                                ctx, "连续推杆 3.2s 未检出有效前向推进（疑似断触或摆镜原地卡滞），先抬镜并重按左摇杆自愈……");
                            stick.release_camera(TouchReleaseReason::Interact);
                            stick.release_move(TouchReleaseReason::Interact);
                            (void)stick.reseat(walk_angle, walk_mag > 0.0 ? walk_mag : 1.0, 0.06);
                            sync_sprint_rearm_on_stick_drop();
                            unconfirmed_walk_s = 0.0;
                            unconfirmed_post_reseat_s = 0.0;
                            unconfirmed_reseated = true;
                            joy_reseated_since_move = true;
                            prev_frame = cap.value.clone();
                            last_motion_t = ctx.clock->now_s();
                            walk_yaw_accum_dx = 0.0;
                            tick_cam_yaw_dx = 0.0;
                            prev_frame_refreshed_this_tick = true;
                        } else if (unconfirmed_walk_s >= 5.2) {
                            detail::emit_warn(
                                ctx, "累计 5.2s 仍无有效前向推进，强制触发绕障/掉头脱困……");
                            unconfirmed_walk_s = 0.0;
                            unconfirmed_post_reseat_s = 0.0;
                            unconfirmed_reseated = false;
                            joy_reseated_since_move = false;
                            trigger_stall = true;
                        }
                    } else if (unconfirmed_reseated && unconfirmed_post_reseat_s >= 2.0 &&
                               !(place_reseated_since_progress && scene.on_tidal_flat)) {
                        detail::emit_warn(
                            ctx, "重按后独立观察 2.0s（累计 5.2s）仍无有效前向推进，强制触发绕障/掉头脱困……");
                        unconfirmed_walk_s = 0.0;
                        unconfirmed_post_reseat_s = 0.0;
                        unconfirmed_reseated = false;
                        joy_reseated_since_move = false;
                        trigger_stall = true;
                    }
                }

                if (!trigger_stall && !prev_frame_refreshed_this_tick && mot < thr && !curved_moving &&
                    !strobe_fwd_scroll &&
                    !(place_reseated_since_progress && scene.on_tidal_flat)) {
                    if (++stall_ticks >= 4) {
                        if (commanded_walk && !joy_reseated_since_move && stick.is_multitouch()) {
                            detail::emit_warn(ctx, "检测到帧间运动停滞，先校准并重按左摇杆确认是否断触……");
                            stick.release_camera(TouchReleaseReason::Interact);
                            stick.release_move(TouchReleaseReason::Interact);
                            (void)stick.calibrate_from_frame(fv);
                            (void)stick.reseat(walk_angle, walk_mag > 0.0 ? walk_mag : 1.0, 0.06);
                            sync_sprint_rearm_on_stick_drop();
                            joy_reseated_since_move = true;
                            stall_ticks = 2; // 若实为撞墙，再过 2 拍 (0.8s) 立即触发绕障
                            prev_frame = cap.value.clone();
                            last_motion_t = ctx.clock->now_s();
                            walk_yaw_accum_dx = 0.0;
                            tick_cam_yaw_dx = 0.0;
                            prev_frame_refreshed_this_tick = true;
                            last_confirmed_fwd_progress_t = last_motion_t;
                            unconfirmed_walk_s = 0.0;
                            unconfirmed_post_reseat_s = 0.0;
                            unconfirmed_reseated = true;
                        } else {
                            joy_reseated_since_move = false;
                            unconfirmed_walk_s = 0.0;
                            unconfirmed_post_reseat_s = 0.0;
                            unconfirmed_reseated = false;
                            trigger_stall = true;
                        }
                    }
                } else if (!prev_frame_refreshed_this_tick && !land_stationary) {
                    stall_ticks = 0;
                    if (mot > 4.0 && land_ok && land_mad >= 2.0 && confirmed_fwd_this_step) bypass_stage = 0;
                }
                if (!prev_frame_refreshed_this_tick && !prev_frame.empty()) {
                    prev_frame = cap.value.clone();
                    last_motion_t = ctx.clock->now_s();
                    walk_yaw_accum_dx = tick_cam_yaw_dx;
                } else {
                    walk_yaw_accum_dx += tick_cam_yaw_dx;
                }
            } else if (!prev_frame_refreshed_this_tick && prev_frame.empty()) {
                prev_frame = cap.value.clone();
                last_motion_t = ctx.clock->now_s();
                walk_yaw_accum_dx = tick_cam_yaw_dx;
            } else {
                walk_yaw_accum_dx += tick_cam_yaw_dx;
            }
            last_tick_frame = cap.value.clone();

            // post_reseat 无进展硬墙钟熔断：一旦经地标停滞执行了左摇杆重按 (place_reseated_since_progress==true)，
            // 若此后真实墙钟 >=4.0s 内仍未检出任何一次 ORB 真实前向位移（且未获 R20-B 平滑浅滩连续光流豁免），
            // 绝不被拍岸白浪伪 mot/shift 无限豁免，立即强制触发掉头脱困，死守总停滞 <8.0s！
            if (!trigger_stall && commanded_walk && place_reseated_since_progress && place_reseat_wall_t > 0.0) {
                const double post_reseat_wall_s = now - place_reseat_wall_t;
                if (post_reseat_wall_s >= 4.0 && last_orb_real_progress_t < place_reseat_wall_t) {
                    detail::emit_warn(
                        ctx, "重按后墙钟 " +
                                 std::to_string(static_cast<int>(std::lround(post_reseat_wall_s * 10.0)) / 10) + "." +
                                 std::to_string(static_cast<int>(std::lround(post_reseat_wall_s * 10.0)) % 10) +
                                 "s 仍无视觉地标真实前向推进（不受白浪伪运动豁免），强制触发绕障/掉头脱困……");
                    joy_reseated_since_move = false;
                    place_reseated_since_progress = false;
                    place_reseat_wall_t = -1e9;
                    post_reseat_fwd_count = 0;
                    unconfirmed_walk_s = 0.0;
                    unconfirmed_post_reseat_s = 0.0;
                    unconfirmed_reseated = false;
                    trigger_stall = true;
                }
            }
        }

        if (trigger_stall) {
            // 卡滞（画面零位移）时优先做一次节流断网/顶号兜底 OCR，避免在陌生暗色掉线弹窗上先白跑转镜滑步脱困。
            if (const auto nr = net_guard.check_throttled(
                    ctx, fv, &stick, 2.0, /*require_visual_hint=*/true, /*unconditional_ocr_interval_s=*/4.0);
                !nr.ok_to_continue()) {
                res.ok = false;
                res.error_code = nr.error_code;
                if (nr.is_fatal()) {
                    network_fatal_triggered = true;
                    res.interrupt_reason = "network_fatal";
                }
                res.message = nr.error_code.empty() ? nr.message : ("[" + nr.error_code + "] " + nr.message);
                session_interrupted = true;
                break;
            } else if (nr.recovered()) {
                no_catch_timer.sync_external_paused_total(route_metrics.paused_s());
                hud_missing_since = -1.0;
                hud_no_ocean_since = -1.0;
                lost_coast_streak = 0;
                unknown_side_scan_fails = 0;
                (void)lock_top_down_pitch(ctx, stick, 4);
                last_pitch_t = ctx.clock->now_s();
                stall_ticks = 0;
                place_history.clear();
                place_warned = false;
                stall_grace_until = last_pitch_t + 2.0;
                prev_frame = {};
                if (nav.active()) nav_trk.reset(last_pitch_t);
                continue;
            }
            const auto rec = recover_from_accidental_dialogue(
                ctx, &stick, 12.0, /*relock_pitch_after=*/true, &fv);
            if (rec.was_blocked) {
                last_dlg_check_t = ctx.clock->now_s();
                last_pitch_t = last_dlg_check_t;
                stall_ticks = 0;
                place_history.clear();
                place_warned = false;
                stall_grace_until = last_dlg_check_t + 2.0;
                prev_frame = {};
                if (nav.active()) nav_trk.reset(last_dlg_check_t);
                continue;
            }
            if (coast_patrol_use_map_nav && nav.active()) {
                nav_trk.flush_yaw();
                if (!stick.is_multitouch() && commanded_walk) {
                    nav::record_kinematic_step(nav, walk_angle, walk_mag, kAccessibilityPushDtS);
                }
            }
            commanded_walk = false;
            if ((walk_time_s - last_stall_walk_s) < 14.0) {
                ++quick_stall_streak;
            } else {
                quick_stall_streak = 0;
            }
            last_stall_walk_s = walk_time_s;

            // 若在浅沙滩/宽滩（纯深海占比 <8%）首次偶发卡滞（且非巨石堆连续卡滞），优先切平视左右扫海找真海面并贴岸；
            // 若已短时连卡（quick_stall_streak >= 1）或正前方有近距巨石，直接跳过扫海走下方 S-curve 掉头，防止撞死在尽头石头上！
            if (scene.raw_deep_ocean_ratio < 0.08 && quick_stall_streak == 0 && close_boulder_sec < 0.3 &&
                (now - last_raised_scan_t) >= 18.0 && (deadline - ctx.clock->now_s()) >= 5.0) {
                stick.release_move();
                detail::emit_info(ctx, "浅滩区域卡滞且深海视野不足，切平视视角左右扫海脱困……");
                const bool raised_ok = scan_360_in_place(ctx, stick, nav, deadline, /*raised=*/true, side,
                                                         coast_track_offset, seg_ai, /*require_turn=*/false,
                                                         /*deep_confirm_min=*/0.025);
                last_raised_scan_t = ctx.clock->now_s();
                last_lost_scan_t = last_raised_scan_t;
                low_raw_ocean_ticks = 0;
                place_history.clear();
                place_warned = false;
                stall_ticks = 0;
                stall_grace_until = ctx.clock->now_s() + 2.0;
                prev_frame = {};
                if (ctx.should_stop()) break;
                if (raised_ok) {
                    coastal_tracker.reset(side);
                    detail::emit_info(ctx, std::string("平视扫海脱困成功，重新锁定海岸：海面在") + side_cn(side));
                    if (nav.active()) nav_trk.reset(ctx.clock->now_s());
                    continue;
                }
                if (run_map_nav_to_coast("浅滩卡滞平视扫海未见大海，切换地图寻路返回海边……") != MapCoastNavOutcome::NotRun) {
                    continue;
                }
            }

            // 卡死瞬间前方检测到木码头禁区时优先走绕码头状态机。
            if (use_contour_2d &&
                (s3_dec.pier_in_no_go_zone || pier_state.detected || pier_cooldown_penetrate) &&
                side != OceanSide::None &&
                (now >= pier_bypass_cooldown_until || pier_cooldown_penetrate)) {
                stick.release_move();
                sync_sprint_rearm_on_stick_drop();
                detail::emit_info(ctx, "2D 贴岸绕行木码头受阻（前方像素 " +
                                           std::to_string(pier_state.ahead_px / 1000) + "k），切换内陆绕码头避让");
                const int stall_eff_feet_px = std::max(pier_state.near_feet_px, pier_state.under_feet_px);
                pier_under_feet_streak = 0;
                stop_cruise_timing();
                const bool bypassed = bypass_pier_obstacle(
                    ctx, stick, nav, side, coast_track_offset, deadline, stall_eff_feet_px, seg_ai,
                    cfg.effective_continuous_sprint(), nullptr, &shot_throttle, &pier_tuning);
                pier_bypass_cooldown_until = ctx.clock->now_s() + (bypassed ? 18.0 : 3.0);
                pier_cooldown_from_failure = !bypassed;
                place_history.clear();
                place_warned = false;
                stall_ticks = 0;
                stall_grace_until = ctx.clock->now_s() + 2.0;
                prev_frame = {};
                if (ctx.should_stop()) break;
                if (bypassed) {
                    dock_trap_failures.reset();
                    ++res.obstacle_bypasses;
                    post_pier_return_until = ctx.clock->now_s() + 14.0;
                    if (auto post_cap = ctx.frames->capture(); post_cap.ok()) {
                        const CoastalSceneSegment post_sc =
                            segment_coastal_scene(post_cap.value.view(), seg_ai, ctx.mapper, cfg.use_onnx, resolve_patrol_beach_seg(ctx, seg_ai, cfg.use_onnx), false);
                        if (post_sc.raw_deep_ocean_ratio < 0.05) {
                            return_seaward_after_bypass(ctx, stick, nav, side, coast_track_offset, 2.4, seg_ai, 0.0,
                                                        /*stop_on_pier=*/true);
                        }
                    }
                    contour_bump_boost_until = ctx.clock->now_s() + 3.5;
                    continue;
                }
                const int trap_rc = try_escape_trapped_on_dock();
                if (trap_rc == 1) continue;
                if (trap_rc == 2) break;
            }

            // 实心死角/峭壁 max_stages==0、正前巨石死角（内陆侧无可走干滩）或短时连卡时不浪费时间轻绕，直接 S-curve 掉头；
            // 开阔海葵浅滩卡滞于深水凹湾时放行 1 阶内陆轻绕（跳过无端 191° 中途折返）。
            const double inland_lane_walkable =
                (side == OceanSide::Left) ? b3d.right_walkable : b3d.left_walkable;
            const bool boulder_deadend_stall =
                b3d.detected ||
                ((now - last_boulder_pressure_t) <= 6.5) ||
                (b3d.area_px_720 >= 22000 && b3d.center_rock >= 0.20 && inland_lane_walkable < 0.18) ||
                (b3d.area_px_720 >= 28000 && b3d.left_walkable < 0.18 && b3d.right_walkable < 0.18 &&
                 b3d.v_span >= 36.0);
            const InlandNudgeBudget budget = detail::select_inland_nudge_budget_for_terrain(
                use_contour_2d,
                quick_stall_streak,
                coast.ocean_ratio,
                walk_time_s,
                last_inland_nudge_walk_s,
                coast.ahead_corridor_water_ratio,
                contour_plan.has_value()
                    ? std::optional<double>(contour_plan->player_ocean_dist_px)
                    : std::nullopt,
                scene.on_tidal_flat,
                boulder_deadend_stall,
                scene.inland_grass_ratio);
            const bool force_turn_quick_stall = ((quick_stall_streak >= 1 || boulder_deadend_stall) && !one_way);
            if (!force_turn_quick_stall && budget.max_stages > 0 && quick_stall_streak == 0 && !ctx.should_stop()) {
                (void)stick.tap_slot("jump_button", 0.04, stick.is_multitouch());
            }
            int cleared = 0;
            // R119 一级脱困（深海直角单向转角滑出，不改变海侧方向、严禁中途错误掉头）：
            // 当角色顶在 90° 深海空气墙转角停滞时，分段向陆侧转镜头约 80°（2×175px，而非旧版 47°），
            // 并关闭 stop_on_front_ocean 避免刚转身即被拐角残余前水秒中断，沿带陆侧偏移方向滑步 0.80s 彻底脱离直角；
            // 仅当 15s 内连续 3 次滑出仍卡死才降级进入后续绕障/掉头。
            if ((ctx.clock->now_s() - last_corner_slide_t) > 15.0) {
                corner_slide_streak = 0;
            }
            // 仅在真正贴近深海/前水转角时才走深海转角一级滑出；
            // 若在宽浅滩/沙滩中部顶到珊瑚礁石（aw<16% 且 fw<8% 且离海>95px），直接交由下方阶梯内陆绕障绕过礁石，
            // 避免连触发 3 次无效滑出耗尽 quick_stall_streak 后被迫中途错误掉头。
            const bool at_water_corner =
                (deep_ahead_water_ratio >= 0.16 ||
                 coast.ahead_corridor_water_ratio >= 0.16 ||
                 coast.feet_water_ratio >= 0.08 ||
                 (contour_plan.has_value() && contour_plan->player_ocean_dist_px <= 95.0));
            const bool can_corner_slide_escape =
                !boulder_deadend_stall && side != OceanSide::None &&
                at_water_corner &&
                corner_slide_streak < 3 &&
                (coast.ocean_ratio >= 0.05 || scene.tidal_ratio >= 0.25) &&
                scene.inland_grass_ratio < 0.35 && !ctx.should_stop();
            if (can_corner_slide_escape) {
                ++corner_slide_streak;
                last_corner_slide_t = ctx.clock->now_s();
                const bool deep_right_angle =
                    (deep_ahead_water_ratio >= 0.28 || coast.feet_water_ratio >= 0.16);
                const int turn_segs = deep_right_angle ? 2 : 1;
                const double turn_seg_px =
                    (side == OceanSide::Left)
                        ? (deep_right_angle ? 175.0 : 210.0)
                        : (deep_right_angle ? -175.0 : -210.0);
                stick.release_camera(TouchReleaseReason::SharpTurn);
                stick.release_move(TouchReleaseReason::SharpTurn);
                for (int ts = 0; ts < turn_segs && !ctx.should_stop(); ++ts) {
                    if (stick.drag_camera(turn_seg_px, 0.0, 4, 0.015, false)) {
                        if (nav.active()) nav_trk.pending_cam_dx += turn_seg_px;
                    }
                    if (ts + 1 < turn_segs) ctx.clock->sleep_s(0.03);
                }
                if (!ctx.should_stop()) {
                    const double slide_ang = (side == OceanSide::Left)
                                                 ? (-VirtualJoystick::kPi * 0.5 + 0.30)
                                                 : (-VirtualJoystick::kPi * 0.5 - 0.30);
                    const auto sr = walk_coastal_guarded(
                        ctx, stick, nav, slide_ang, 0.80, side, coast_track_offset,
                        /*stop_on_ocean=*/false, /*stop_on_front_ocean=*/false,
                        /*stop_on_shore_lane=*/false, /*stop_if_ocean_lost=*/false,
                        0.02, 0.14, 3, nullptr, /*stop_on_pier=*/true, seg_ai, false, 0.90, true, true);
                    if (sr != GuardWalkStatus::Stopped && sr != GuardWalkStatus::Stalled) {
                        cleared = 1;
                        detail::emit_info(ctx, "深海转角一级滑出脱困完成（第 " +
                                                   std::to_string(corner_slide_streak) +
                                                   "/3 次，保持原方向继续巡海）");
                    }
                }
            }
            if (cleared == 0 && !force_turn_quick_stall && budget.max_stages > 0 && side != OceanSide::None) {
                last_inland_nudge_walk_s = walk_time_s;
                ++res.obstacle_bypass_attempts;
                // 开阔沙滩/浅滩上首次卡滞且非巨石死角、非草坪内陆时（例如夕阳/灰木码头未被木色掩码命中，
                // 角色顶在码头护栏/木箱/宽坡道边），放行至多 3 阶渐进内陆绕障（每步仍受草地/雪地硬边界与海面门控保护），
                // 避免 1 阶 0.28s 横移不够绕过宽码头而提前 180° 折返。
                const int eff_max_stages =
                    (!boulder_deadend_stall && scene.inland_grass_ratio < 0.12 &&
                     coast.ocean_ratio >= 0.08 && quick_stall_streak == 0)
                        ? std::max(budget.max_stages, 3)
                        : budget.max_stages;
                cleared = try_inland_bypass_with_recovery(
                    ctx, stick, nav, side, coast_track_offset,
                    eff_max_stages, std::min(budget.min_ocean_ratio, 0.02), seg_ai,
                    cfg.effective_continuous_sprint(),
                    /*avoid_pier=*/(pier_state.total_px >= 3500 || pier_state.in_no_go_zone));
                // 内陆阶梯绕障受阻时（例如贴靠木桥外侧桥柱，内陆侧即为木桥栏杆/坡道），
                // 若海侧仍有充裕干滩缓冲（>=110px）且未涉水、非巨石死角，先尝试单次受保护海侧微绕，
                // 绕过单根桥柱/路标即可继续巡海，避免在桥边提前 180° 折返。
                if (cleared == 0 && !ctx.should_stop() && !boulder_deadend_stall &&
                    coast.feet_water_ratio < 0.05 && coast.ahead_corridor_water_ratio < 0.15 &&
                    contour_plan.has_value() && contour_plan->player_ocean_dist_px >= 110.0) {
                    const double seaward_ang = (side == OceanSide::Left) ? VirtualJoystick::kPi : 0.0;
                    const double back_seaward_ang =
                        (side == OceanSide::Left) ? (VirtualJoystick::kPi * 0.75) : (VirtualJoystick::kPi * 0.25);
                    const double fwd_ang = -VirtualJoystick::kPi * 0.5;
                    const auto r_bs = walk_coastal_guarded(
                        ctx, stick, nav, back_seaward_ang, 0.28, side, coast_track_offset,
                        /*stop_on_ocean=*/false, /*stop_on_front_ocean=*/true,
                        /*stop_on_shore_lane=*/true, /*stop_if_ocean_lost=*/false,
                        0.04, 0.10, 3, nullptr, /*stop_on_pier=*/false, seg_ai, false, 0.80);
                    if (r_bs != GuardWalkStatus::Stopped) {
                        const auto r_sw = walk_coastal_guarded(
                            ctx, stick, nav, seaward_ang, 0.42, side, coast_track_offset,
                            /*stop_on_ocean=*/false, /*stop_on_front_ocean=*/true,
                            /*stop_on_shore_lane=*/true, /*stop_if_ocean_lost=*/false,
                            0.04, 0.10, 3, nullptr, /*stop_on_pier=*/false, seg_ai, false, 0.80);
                        if (r_sw == GuardWalkStatus::Done || r_sw == GuardWalkStatus::Ocean) {
                            const auto r_fw = walk_coastal_guarded(
                                ctx, stick, nav, fwd_ang, 0.95, side, coast_track_offset,
                                /*stop_on_ocean=*/true, /*stop_on_front_ocean=*/true,
                                /*stop_on_shore_lane=*/false, /*stop_if_ocean_lost=*/false,
                                0.04, 0.12, 3, nullptr, /*stop_on_pier=*/true, seg_ai, false, 0.85);
                            if (r_fw == GuardWalkStatus::Done) {
                                cleared = 1;
                                PETIT_DBG_LOG(ctx, "[PATROL_EVT] seaward_post_bypass_ok side=" +
                                                       std::string(side == OceanSide::Left ? "L" : "R") +
                                                       " dist=" +
                                                       std::to_string(static_cast<int>(contour_plan->player_ocean_dist_px)) +
                                                       "px");
                            }
                        }
                    }
                }
            }
            if (cleared > 0) {
                ++res.obstacle_bypasses;
                bypass_stage = cleared;
                if (use_contour_2d) {
                    contour_bump_boost_until = ctx.clock->now_s() + 3.5;
                }
                nav_trk.recovery_cooldown_until = -1e9;
                detail::emit_info(ctx, "阶梯内陆绕障成功（第 " + std::to_string(cleared) + " 阶），继续巡海");
                nav_did_discrete_step = true;
            } else {
                if (one_way) { res.message = "单程遇阻绕障失败结束"; session_interrupted = true; break; }
                if (budget.max_stages == 0) {
                    detail::emit_info(ctx, "当前卡死不满足内陆轻绕预算，直接执行 S-curve 掉头");
                } else {
                    detail::emit_warn(ctx, "阶梯绕障受阻，已退回海侧并执行 S-curve 掉头");
                }
                do_turn_around();
                nav_did_discrete_step = true;
            }
            if (cleared > 0) {
                place_history.clear();
                place_warned = false;
                last_place_sample_walk = walk_time_s;
                stall_grace_until = ctx.clock->now_s() + 0.8;
                stall_ticks = 0;
            }
            // 掉头成功时上面已保留最近样本；失败时这里绝不能把 stall 状态一并清空。
            prev_frame = {};
        }

        prev_tick_walked = commanded_walk;
        if (coast_patrol_use_map_nav || nav.has_map_anchor()) {
            const bool sprinting =
                stick.is_multitouch() && commanded_walk &&
                (frame_vis_sprinting_known ? frame_vis_sprinting : detect_is_sprinting(fv, *ctx.mapper));
            // For a held stick, account for inference and camera gesture time
            // between captures. Never count that time before the first push.
            const double since = walked_prev_tick && commanded_walk ? now : ctx.clock->now_s();
            nav_trk.end_tick(stick, nav_did_discrete_step, commanded_walk, walk_angle, walk_mag,
                             std::move(cap.value), since, sprinting);
        }
        ctx.clock->sleep_s(scene.from_onnx ? (pier_tuning.pure_yaw_steer_enabled ? 0.02 : 0.06) : 0.12);
    }

    stop_cruise_timing();
    if (coast_patrol_use_map_nav) {
        nav_trk.flush_final(ctx.clock->now_s());
    }
    if (ctx.should_stop()) {
        stick.stop_and_lock(TouchReleaseReason::UserStop);
    } else {
        stick.release_all(TouchReleaseReason::UserStop);
    }
    res.footprints_claimed = fp_state.total_claimed;
    append_radiant_summary(res);
    if (!cfg.patrol_only && (funnel.casts() > 0 || funnel.verify_rejects() > 0)) {
        detail::emit_info(ctx, funnel.format_summary_cn(ctx.clock->now_s() - start_t));
    }
    const bool manual_stopped = ctx.should_stop() && !network_fatal_triggered;
    if (manual_stopped) {
        res.ok = false;
        res.interrupt_reason.clear();
        res.message = "已手动停止";
    } else if (res.message.empty()) {
        res.message = use_custom_stop ? "已达自定义最长时长" : "巡海时长到期";
    }
    const std::string_view final_status =
        manual_stopped ? "stopped" : ((!res.ok || session_interrupted) ? "interrupted" : "completed");
    session_guard.finish(final_status,
                         (final_status == "interrupted") ? std::string_view(res.interrupt_reason) : std::string_view{});
    return res;
}

PatrolFishingResult run_coastal_fishing_from_json(TaskContext& ctx,
                                                  std::string_view json_text,
                                                  double default_offset,
                                                  std::string_view action_name,
                                                  const PatrolConfigRuntimeMeta* runtime_meta) {
    // S1 首次触控前本地校验：必须在任何截屏跳过点击、锁俯视角或摇杆推杆前完成并即时回执（零阻塞）。
    const PatrolConfigValidationResult validation =
        parse_and_validate_patrol_fishing_config(json_text, default_offset, action_name);
    (void)emit_patrol_config_ack_v2(ctx, validation, action_name, runtime_meta);
    if (!validation.ok) {
        if (ctx.touch != nullptr) {
            ctx.touch->release_all();
        }
        PatrolFishingResult rejected{};
        rejected.ok = false;
        rejected.error_code = validation.reject_code;
        rejected.message = validation.reject_reason;
        detail::emit_warn(ctx, "配置校验拒绝运行 [" + rejected.error_code + "]：" + rejected.message);
        return rejected;
    }
    return run_coastal_fishing(ctx, validation.config);
}

// ---- PetitRiverFishing（河流巡逻钓鱼，统一接入 NavSession + 全程步行禁疾跑） ----

PatrolFishingResult run_river_fishing(TaskContext& ctx, const PatrolFishingConfig& cfg) {
    PatrolFishingResult res{};
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper) {
        res.ok = false;
        res.message = "缺少必要依赖";
        return res;
    }
    RouteMetrics route_metrics(ctx, "PetitRiverFishing");

    VirtualJoystick stick(*ctx.touch, *ctx.mapper, *ctx.clock);
    // S4 单一执行者停止保护：任意转镜/等待阶段命中 ctx.should_stop() 立即全触点释放并锁止，退出作用域自动解绑。
    struct ScopedStickStopProbe {
        VirtualJoystick& s;
        ScopedStickStopProbe(VirtualJoystick& stick_ref, const TaskContext& task_ctx) : s(stick_ref) {
            s.set_external_stop_probe([&task_ctx]() { return task_ctx.should_stop(); });
        }
        ~ScopedStickStopProbe() noexcept { s.set_external_stop_probe({}); }
    } stick_stop_probe(stick, ctx);
    VisionHysteresisGuard vision_hysteresis;
    vision_hysteresis.reset(ctx.clock->now_s());
    nav::NavSession nav;
    nav::NavSessionOptions nav_opt{};
    nav_opt.use_cached_map = cfg.use_cached_map;
    nav_opt.island_id = cfg.island_id;
    nav_opt.auto_jump_on_prompt = cfg.auto_jump;
    (void)nav.try_attach(ctx, "river_fishing", nav_opt);
    nav.set_auto_jump_on_prompt(cfg.auto_jump);
    nav::NavIdleGuard nav_idle_guard{&nav};
    (void)lock_top_down_pitch(ctx, stick);

    IlluminantCache illum(IlluminantCache::kDefaultRefreshIntervalS);
    TemporalIlluminantEMA ema(0.08, 0.15);
    const double start_t = ctx.clock->now_s();
    detail::HudFootprintsClaimState fp_state{};
    fp_state.configure_scheduler(cfg.footprints_schedule, start_t);
    FishingFunnel funnel{};
    ScopedFishingFunnelBinding funnel_bind(&funnel, "river");
    double river_find_t0 = start_t;
    bool river_startup_fp_checked = false;
    double last_river_fp_poll_t = -1e9;
    const bool use_custom_stop = cfg.custom_stop;
    const int eff_max_catches = cfg.effective_max_catches();
    const double eff_patrol_minutes =
        use_custom_stop
            ? ((cfg.custom_max_duration_minutes > 0.0) ? cfg.custom_max_duration_minutes : kUnboundedStopMinutes)
            : cfg.patrol_minutes;
    const double deadline = start_t + std::max(1.0, eff_patrol_minutes * 60.0);
    const bool one_way = (cfg.patrol_mode == "one_way");
    double last_hb_t = start_t;
    double last_call_check_t = -1e9;
    double last_friend_popup_t = -1e9;
    double last_dlg_check_t = -1e9;
    bool river_rod_checked = false;
    NetworkReconnectGuard net_guard{};
    detail::emit_info(ctx, "开始河流巡逻钓鱼（步行禁疾跑）：模式=" + std::string(one_way ? "单程" : "往返") +
                               "，时长=" +
                               ((use_custom_stop && cfg.custom_max_duration_minutes <= 0.0)
                                    ? std::string("不限(24h兜底)")
                                    : (std::to_string(static_cast<int>(std::lround(eff_patrol_minutes))) + "分钟")) +
                               "，目标=" + (eff_max_catches > 0 ? (std::to_string(eff_max_catches) + "条") : std::string("不限")));

    PatrolSessionStats session_stats{"river_fishing", "river", {}, start_t, 0, 0, 0};
    bool session_interrupted = false;
    bool network_fatal_triggered = false;
    detail::FishSessionMetricGuard session_guard(
        ctx, "river_fishing", "river", start_t, [&]() {
            detail::FishSessionEndMetric m{};
            m.interrupt_reason = res.interrupt_reason;
            m.casts = res.casts_attempted;
            m.catches = res.total_catches;
            m.radiant_catches = res.radiant_catches;
            m.new_catches = res.new_catches;
            m.red_events = res.red_events;
            m.eats = res.eat_attempts;
            m.escaped = session_stats.escaped;
            m.bite_timeouts = session_stats.bite_timeouts;
            m.reel_timeouts = session_stats.reel_timeouts;
            m.timeouts = session_stats.timeouts();
            return m;
        });
    session_stats.session_id = session_guard.session_id();

    OceanSide side = OceanSide::None;
    int lost_streak = 0;
    int beach_streak = 0;
    int stall_ticks = 0;
    int fish_confirm_streak = 0;
    std::optional<Point> river_fish_confirm_pt;
    auto clear_river_fish_confirm = [&]() {
        fish_confirm_streak = 0;
        river_fish_confirm_pt.reset();
    };
    double last_pitch_t = start_t;
    double last_motion_t = start_t;
    Image prev_frame;
    NavMotionTracker nav_trk;
    nav_trk.init(nav, start_t);

    while (ctx.clock->now_s() < deadline && !ctx.should_stop()) {
        if (eff_max_catches > 0 && res.total_catches >= eff_max_catches) {
            res.message = (use_custom_stop ? "已达自定义目标上鱼数（" : "已达目标上鱼数（") +
                          std::to_string(res.total_catches) + " 条）";
            break;
        }

        auto cap = ctx.frames->capture();
        if (!cap.ok()) { res.ok = false; res.message = "截屏失败: " + cap.error; break; }
        const ImageView fv = cap.value.view();
        const double now = ctx.clock->now_s();
        bool did_nav_recovery = false;
        bool nav_did_discrete_step = false;
        bool commanded_walk = false;
        double walk_angle = -VirtualJoystick::kPi * 0.5;
        double walk_mag = 0.0;
        nav_trk.begin_tick(cap.value, now);

        if (detail::dismiss_incoming_call_if_present(ctx, fv, last_call_check_t, 1.5)) {
            if (!stick.is_multitouch()) {
                stick.release_move();
            }
            clear_river_fish_confirm();
        }
        if (const auto nr = net_guard.check_throttled(
                ctx, fv, &stick, 2.0, /*require_visual_hint=*/true, /*unconditional_ocr_interval_s=*/8.0);
            !nr.ok_to_continue()) {
            res.ok = false;
            res.error_code = nr.error_code;
            if (nr.is_fatal()) {
                network_fatal_triggered = true;
                res.interrupt_reason = "network_fatal";
            }
            res.message = nr.error_code.empty() ? nr.message : ("[" + nr.error_code + "] " + nr.message);
            session_interrupted = true;
            break;
        } else if (nr.recovered()) {
            (void)lock_top_down_pitch(ctx, stick, 3);
            last_pitch_t = ctx.clock->now_s();
            prev_frame = {};
            lost_streak = 0;
            stall_ticks = 0;
            clear_river_fish_confirm();
            nav_trk.reset(last_pitch_t);
            continue;
        }
        if (detail::dismiss_friend_summary_if_present(ctx, fv, last_friend_popup_t, 1.2)) {
            stick.release_move();
            (void)lock_top_down_pitch(ctx, stick, 3);
            last_pitch_t = ctx.clock->now_s();
            prev_frame = {};
            clear_river_fish_confirm();
            nav_trk.reset(last_pitch_t);
            continue;
        }
        if ((now - last_dlg_check_t) >= 3.0) {
            last_dlg_check_t = now;
            const auto rec = recover_from_accidental_dialogue(ctx, &stick, 12.0, /*relock_pitch_after=*/true, &fv);
            if (rec.was_blocked) {
                last_pitch_t = ctx.clock->now_s();
                prev_frame = {};
                clear_river_fish_confirm();
                nav_trk.reset(last_pitch_t);
                continue;
            }
        }
        (void)ema.update(fv);

        if (check_bag_full(ctx, fv)) {
            res.message = "背包已满或工具损坏，停止河流巡逻";
            session_interrupted = true;
            detail::emit_warn(ctx, res.message);
            break;
        }
        // 开局先确保手持钓竿，避免空手态下 is_idle_hud=false 阻断自动补食预检。
        if (!river_rod_checked) {
            river_rod_checked = true;
            if (ctx.hud_probe && !ctx.hud_probe->is_rod_equipped(fv, *ctx.mapper)) {
                stick.release_move();
                detail::ensure_rod_equipped(ctx, fv);
                prev_frame = {};
                clear_river_fish_confirm();
                continue;
            }
        }
        if (!ensure_stamina_ok(ctx, stick, fv, cfg.auto_eat, res.eat_attempts)) {
            res.message = "体力不足且无法自动补食，停止河流巡逻";
            session_interrupted = true;
            detail::emit_warn(ctx, res.message);
            break;
        }
        if (cfg.auto_claim_footprints && !ctx.should_stop() && ctx.clock->now_s() < deadline &&
            (!river_startup_fp_checked || (now - last_river_fp_poll_t) >= 3.0)) {
            const FootprintsBoundaryKind boundary =
                river_startup_fp_checked ? FootprintsBoundaryKind::PatrolGap : FootprintsBoundaryKind::Startup;
            river_startup_fp_checked = true;
            last_river_fp_poll_t = now;
            const auto fp_r = detail::maybe_claim_hud_footprints_scheduled(ctx, fv, fp_state, boundary);
            res.footprints_claimed = fp_state.total_claimed;
            if (fp_r.triggered && !ctx.should_stop()) {
                stick.release_move();
                if (!fp_r.returned_to_hud) {
                    res.message = "足迹领奖后未能确认返回主世界 HUD，安全停止河流巡逻";
                    session_interrupted = true;
                    detail::emit_warn(ctx, res.message);
                    break;
                }
                (void)lock_top_down_pitch(ctx, stick, 3);
                last_pitch_t = ctx.clock->now_s();
                prev_frame = {};
                clear_river_fish_confirm();
                nav_trk.reset(last_pitch_t);
                continue;
            }
        }
        if (now - last_hb_t >= 15.0) {
            last_hb_t = now;
            detail::emit_info(ctx, "沿河巡逻中（" + std::to_string(static_cast<int>(std::lround(now - start_t))) +
                                       "s）：上鱼 " + std::to_string(res.total_catches) +
                                       " / 抛竿 " + std::to_string(res.casts_attempted) +
                                       " / 鱼影 " + std::to_string(res.fish_sighted) +
                                       " / 掉头 " + std::to_string(res.turnarounds));
        }

        // 0. NavSession 区域护栏（#166）：漂出 river_fishing 允许区时优先 A* 回位。
        bool out_of_zone = false;
        if (nav.active()) {
            const nav::Pose2D pose = nav.pose();
            out_of_zone = nav.has_zone_constraints("river_fishing") &&
                          !nav.is_point_allowed(static_cast<float>(pose.x), static_cast<float>(pose.y), "river_fishing");
            if (out_of_zone && !nav_trk.prev_out_of_zone) {
                nav_trk.recovery_cooldown_until = -1e9;
                nav_trk.recovery_stalls = 0;
            }
            nav_trk.prev_out_of_zone = out_of_zone;
            if (out_of_zone && now >= nav_trk.recovery_cooldown_until) {
                did_nav_recovery = true;
                bool arrived = false;
                if (nav::try_nav_shore_recovery(ctx, stick, nav, cap.value, nav_trk.prev_frame, "river_fishing",
                                                nav.is_stalled(), lost_streak >= 6,
                                                /*out_of_zone_only=*/(lost_streak < 6),
                                                nav_trk.recovery_stalls, arrived)) {
                    if (arrived) {
                        lost_streak = 0;
                        stall_ticks = 0;
                    }
                    prev_frame = {};
                    clear_river_fish_confirm();
                    nav_trk.reset(ctx.clock->now_s());
                    continue;
                }
                nav_trk.recovery_cooldown_until = now + 1.0;
            }
        }

        // 每 12s 轻压俯角保持清晰河面视野（并发不打断行走）；压角成功后立即跳过旧帧重新抓帧分割。
        if (now - last_pitch_t >= 12.0) {
            last_pitch_t = now;
            if (stick.drag_camera(0.0, 110.0, 3, 0.012, /*resume_move=*/true)) {
                clear_river_fish_confirm();
                prev_frame = {};
                continue;
            }
        }

        const Vec3f* ref_ptr = ema.has_ref() ? &ema.ref_bgr() : nullptr;
        const auto rv = segment_river_water(fv, ref_ptr);
        if (rv.rejected_map_overlay) {
            clear_river_fish_confirm();
            ctx.clock->sleep_s(0.4);
            continue;
        }
        if (rv.rejected_coastal_beach) {
            clear_river_fish_confirm();
            if (++beach_streak >= 4) {
                detail::emit_info(ctx, "检测到前方偏向海滩水域，转向回找河岸");
                if (stick.drag_camera(220.0, 0.0, 4, 0.015, false)) {
                    nav::record_cam_drag_yaw(nav, 220.0);
                }
                beach_streak = 0;
            }
            ctx.clock->sleep_s(0.15);
            continue;
        }
        beach_streak = 0;

        if (rv.river_ratio >= 0.025) {
            lost_streak = 0;
            if (side == OceanSide::None) side = detect_ocean_side(rv.mask_small.view());
            const FishDetectorOnnx* river_fish_ai =
                (cfg.use_onnx && ctx.coastal_ai != nullptr && ctx.coastal_ai->fish.ready())
                    ? &ctx.coastal_ai->fish
                    : nullptr;
            auto search_timing = !out_of_zone ? route_metrics.measure(RoutePhase::FishSearch) : RouteMetrics::Span{};
            const double river_det_t0 = ctx.clock->now_s();
            const auto fishes = !out_of_zone
                                    ? detect_river_fish_shadows(fv, *ctx.mapper, &rv,
                                                                ctx.fish_detector, cfg.use_onnx,
                                                                cfg.target_quality, river_fish_ai)
                                    : std::vector<FishShadow>{};
            const double river_det_s = std::max(0.0, ctx.clock->now_s() - river_det_t0);
            if (!out_of_zone) {
                funnel.record_stage_s(FunnelStage::Recognition, river_det_s);
            }
            search_timing.finish();
            if (!fishes.empty()) {
                // 02-31: 河钓两帧确认要求同鱼邻域距离配对（<=160px@720p）；首帧停步复核防漂移，遮挡/拖镜/丢失全分支清零。
                const auto matched_fish = detail::update_river_fish_confirm_streak(
                    fish_confirm_streak, river_fish_confirm_pt, fishes, ctx.mapper->scale());
                if (!matched_fish.has_value()) {
                    stick.release_camera(TouchReleaseReason::Interact);
                    stick.release_move(TouchReleaseReason::Interact);
                    prev_frame = {};
                    ctx.clock->sleep_s(0.08);
                    continue;
                }
                if (matched_fish.has_value()) {
                    const double river_find_s = std::max(0.0, ctx.clock->now_s() - river_find_t0);
                    funnel.record_stage_s(FunnelStage::FindFish, river_find_s);
                    PETIT_DBG_LOG(ctx, "[TELEM][FIND] algo=river find_ms=" +
                                           std::to_string(static_cast<int>(std::lround(river_find_s * 1000.0))) +
                                           " det_ms=" +
                                           std::to_string(static_cast<int>(std::lround(river_det_s * 1000.0))) +
                                           " xy=(" + std::to_string(matched_fish->cx) + "," +
                                           std::to_string(matched_fish->cy) + ")" +
                                           " n=" + std::to_string(fishes.size()));
                    res.fish_sighted += static_cast<int>(fishes.size());
                    clear_river_fish_confirm();
                    stick.release_camera(TouchReleaseReason::Interact);
                    stick.release_move(TouchReleaseReason::Interact);
                    if (nav.active()) nav.publish_state("fishing", std::nullopt, {}, false);
                    FishShadow river_target = *matched_fish;
                    auto reacquire_fn = [&](const ImageView& rf) {
                        return detect_river_fish_shadows(rf, *ctx.mapper, nullptr,
                                                         ctx.fish_detector, cfg.use_onnx, cfg.target_quality,
                                                         river_fish_ai);
                    };
                    double river_aim_cam_dx = 0.0;
                    double river_aligned_deg = 9999.0;
                    center_camera_on_fish(ctx, stick, river_target, reacquire_fn, river_aim_cam_dx,
                                          /*max_total_cam_dx=*/460.0, /*max_iters=*/3, cfg.cast_strategy,
                                          std::nullopt, &river_aligned_deg);
                    const std::optional<double> river_body_heading =
                        (river_aligned_deg < 9000.0) ? std::optional<double>(river_aligned_deg) : std::nullopt;
                    auto river_water_mask_fn = [&](const ImageView& rf) -> Image {
                        return segment_river_water(rf, ref_ptr).mask_small;
                    };
                    // 河道靠岸理想距离保持在 168px（高于 145px 近距盲区线），避免先走近再被迫 180° 后退导致回不过头。
                    approach_fish_in_topdown_view(ctx, stick, river_target, reacquire_fn, river_water_mask_fn,
                                                  /*trigger_dist_720=*/195.0, /*ideal_dist_720=*/168.0, /*max_steps=*/5);
                    const int est_river_dist = static_cast<int>(std::lround(
                        estimate_topdown_fish_dist_720(*ctx.mapper, {river_target.cx, river_target.cy})));
                    detail::emit_info(ctx, "两帧确认 " + std::to_string(fishes.size()) + " 条河鱼影，俯视估距 " +
                                               std::to_string(est_river_dist) + "px，瞄准鱼身 (" +
                                               std::to_string(river_target.cx) + "," +
                                               std::to_string(river_target.cy) + ")……");
                    const double river_cycle_t0 = ctx.clock->now_s();
                    const int r_casts_before = res.casts_attempted;
                    const int r_esc_before = session_stats.escaped;
                    const int r_bite_to_before = session_stats.bite_timeouts;
                    const int r_reel_to_before = session_stats.reel_timeouts;
                    const auto f_res = attempt_fish_with_stamina_retry(
                        ctx, stick, cfg, illum, res, last_call_check_t, river_target,
                        /*strict_hit=*/(ctx.vision && ctx.vision->bobber.has_templates()),
                        /*cancel_down=*/false, side, reacquire_fn,
                        /*guard_competitor=*/false, {}, 1e18, &river_aim_cam_dx,
                        {}, {}, river_water_mask_fn, &session_stats, river_body_heading);
                    const int r_delta_casts = std::max(0, res.casts_attempted - r_casts_before);
                    for (int dc = 0; dc < r_delta_casts; ++dc) funnel.record_cast();
                    if (f_res == FishAttemptResult::Caught) {
                        funnel.record_catch();
                    } else if (f_res == FishAttemptResult::CastRejected) {
                        funnel.record_verify_reject();
                    } else if (f_res == FishAttemptResult::Missed || f_res == FishAttemptResult::OutOfRange) {
                        const int d_hooked_lost = std::max(0, session_stats.escaped - r_esc_before) +
                                                  std::max(0, session_stats.reel_timeouts - r_reel_to_before);
                        const int d_bite_to = std::max(0, session_stats.bite_timeouts - r_bite_to_before);
                        if (d_hooked_lost > 0 || d_bite_to > 0) {
                            for (int i = 0; i < d_hooked_lost; ++i) funnel.record_hooked_lost();
                            for (int i = 0; i < d_bite_to; ++i) funnel.record_empty_cast();
                        } else if (r_delta_casts > 0) {
                            funnel.record_hooked_lost();
                        } else {
                            funnel.record_aim_cancel();
                        }
                    }
                    const double river_cycle_s = std::max(0.0, ctx.clock->now_s() - river_cycle_t0);
                    funnel.record_stage_s(FunnelStage::Cycle, river_cycle_s);
                    PETIT_DBG_LOG(ctx, "[TELEM][CYCLE] algo=river outcome=" +
                                           std::string(f_res == FishAttemptResult::Caught ? "caught"
                                                       : (f_res == FishAttemptResult::CastRejected ? "rejected" : "miss")) +
                                           " total_ms=" +
                                           std::to_string(static_cast<int>(std::lround(river_cycle_s * 1000.0))) +
                                           " casts=" + std::to_string(r_delta_casts));
                    river_find_t0 = ctx.clock->now_s();
                    if (funnel.should_emit_periodic(10)) {
                        funnel.mark_periodic_emitted();
                        detail::emit_info(ctx, funnel.format_periodic_cn(ctx.clock->now_s() - start_t));
                    }
                    if (f_res == FishAttemptResult::StaminaStop) {
                        res.message = "河钓体力耗尽且无法自动补食，安全停止";
                        session_interrupted = true;
                        detail::emit_warn(ctx, res.message);
                        break;
                    }
                    if (f_res == FishAttemptResult::Aborted) {
                        if (!ctx.should_stop()) {
                            if (auto ac = ctx.frames->capture(); ac.ok() && !ac.value.empty()) {
                                const auto nr =
                                    net_guard.check_and_recover(ctx, ac.value.view(), &stick, false);
                                if (nr.recovered()) {
                                    lost_streak = 0;
                                    stall_ticks = 0;
                                    (void)lock_top_down_pitch(ctx, stick, 3);
                                    last_pitch_t = ctx.clock->now_s();
                                    prev_frame = {};
                                    if (nav.active()) nav_trk.reset(last_pitch_t);
                                    continue;
                                }
                                if (!nr.ok_to_continue()) {
                                    res.ok = false;
                                    res.error_code = nr.error_code;
                                    if (nr.is_fatal()) {
                                        network_fatal_triggered = true;
                                        res.interrupt_reason = "network_fatal";
                                    }
                                    res.message = nr.error_code.empty()
                                                      ? nr.message
                                                      : ("[" + nr.error_code + "] " + nr.message);
                                }
                            }
                        }
                        if (!res.ok || (!ctx.should_stop() && ctx.clock->now_s() < deadline)) {
                            session_interrupted = true;
                        }
                        break;
                    }
                    if (f_res == FishAttemptResult::Caught && nav.active()) {
                        nav.notify_event_completed();
                    }
                    if (!ctx.should_stop()) {
                        if (std::abs(river_aim_cam_dx) >= 15.0) {
                            (void)stick.drag_camera(-river_aim_cam_dx, 0.0, 6, 0.022, /*resume_move=*/false);
                        }
                        (void)recover_from_accidental_dialogue(ctx, &stick, 6.0, /*relock_pitch_after=*/false);
                        (void)lock_top_down_pitch(ctx, stick, 3);
                        last_pitch_t = ctx.clock->now_s();
                        if (f_res == FishAttemptResult::Caught && cfg.auto_claim_footprints &&
                            !ctx.should_stop() && ctx.clock->now_s() < deadline &&
                            (cfg.max_catches <= 0 || res.total_catches < cfg.max_catches)) {
                            if (auto fc = ctx.frames->capture(); fc.ok() && !fc.value.empty()) {
                                const auto fp_r = detail::maybe_claim_hud_footprints_scheduled(
                                    ctx, fc.value.view(), fp_state, FootprintsBoundaryKind::AfterCatch);
                                res.footprints_claimed = fp_state.total_claimed;
                                if (fp_r.triggered && !ctx.should_stop()) {
                                    if (fp_r.returned_to_hud) {
                                        (void)lock_top_down_pitch(ctx, stick, 3);
                                        last_pitch_t = ctx.clock->now_s();
                                    } else {
                                        res.message = "钓获后足迹领奖未能确认返回主世界 HUD，安全停止河流巡逻";
                                        session_interrupted = true;
                                        detail::emit_warn(ctx, res.message);
                                        break;
                                    }
                                }
                            }
                        }
                    }
                    last_hb_t = ctx.clock->now_s();
                    prev_frame = {};
                    nav_trk.reset(ctx.clock->now_s());
                    continue;
                }
            } else {
                clear_river_fish_confirm();
            }

            if (nav.active()) nav.publish_state("patrol_river", std::nullopt, {}, false);
            const auto bank = analyze_coastline(rv.mask_small.view(), side, cfg.offset_px_720);
            if (bank.steer_err_x_720.has_value()) {
                const double err = *bank.steer_err_x_720;
                const double pivot_thresh = stick.is_multitouch() ? 240.0 : 195.0;
                if (std::abs(err) > pivot_thresh) {
                    stick.release_move();
                    const double dx = std::clamp(err * 0.42, -260.0, 260.0);
                    if (stick.drag_camera(dx, 0.0, 4, 0.015, false)) {
                        if (nav.active()) nav_trk.pending_cam_dx += dx;
                    }
                } else {
                    if (stick.walk_forward(1.0)) {
                        commanded_walk = true;
                        walk_angle = -VirtualJoystick::kPi * 0.5;
                        walk_mag = 1.0;
                    }
                    if (std::abs(err) > 34.0) {
                        const double dx = std::clamp(err * 0.28, -145.0, 145.0);
                        if (stick.drag_camera(dx, 0.0, 3, 0.012, true)) {
                            if (nav.active()) nav_trk.pending_cam_dx += dx;
                        }
                    }
                }
            } else if (stick.walk_forward(1.0)) {
                commanded_walk = true;
                walk_angle = -VirtualJoystick::kPi * 0.5;
                walk_mag = 1.0;
            }
        } else {
            clear_river_fish_confirm();
            ++lost_streak;
            if (lost_streak == 6) {
                const auto nr = net_guard.check_and_recover(ctx, fv, &stick, /*require_visual_hint=*/false);
                if (!nr.ok_to_continue()) {
                    res.ok = false;
                    res.error_code = nr.error_code;
                    if (nr.is_fatal()) {
                        network_fatal_triggered = true;
                        res.interrupt_reason = "network_fatal";
                    }
                    res.message = nr.error_code.empty() ? nr.message : ("[" + nr.error_code + "] " + nr.message);
                    session_interrupted = true;
                    break;
                }
                if (nr.recovered()) {
                    (void)lock_top_down_pitch(ctx, stick, 3);
                    last_pitch_t = ctx.clock->now_s();
                    lost_streak = 0;
                    stall_ticks = 0;
                    prev_frame = {};
                    nav_trk.reset(last_pitch_t);
                    continue;
                }
            }
            if (nav.active() && !did_nav_recovery && lost_streak >= 6 &&
                now >= nav_trk.recovery_cooldown_until) {
                did_nav_recovery = true;
                nav_trk.flush_yaw();
                bool arrived = false;
                const double river_nav_t0 = ctx.clock->now_s();
                const bool nav_ran = nav::try_nav_shore_recovery(
                    ctx, stick, nav, cap.value, nav_trk.prev_frame, "river_fishing",
                    nav.is_stalled(), /*target_missing=*/true,
                    /*out_of_zone_only=*/false, nav_trk.recovery_stalls, arrived);
                const double river_nav_s = std::max(0.0, ctx.clock->now_s() - river_nav_t0);
                if (nav_ran) {
                    funnel.record_stage_s(FunnelStage::PatrolNav, river_nav_s);
                    PETIT_DBG_LOG(ctx, "[TELEM][NAV] algo=river mode=shore_recovery ms=" +
                                           std::to_string(static_cast<int>(std::lround(river_nav_s * 1000.0))) +
                                           " arrived=" + std::to_string(arrived ? 1 : 0));
                    if (arrived) {
                        lost_streak = 0;
                        stall_ticks = 0;
                    }
                    prev_frame = {};
                    nav_trk.reset(ctx.clock->now_s());
                    continue;
                }
                nav_trk.recovery_cooldown_until = now + 1.0;
            }
            if (lost_streak >= 10) {
                if (one_way) { res.message = "单程河道结束"; break; }
                stick.release_move();
                if (stick.drag_camera(220.0, 0.0, 4, 0.015, false)) {
                    nav::record_cam_drag_yaw(nav, 220.0);
                }
                ++res.turnarounds;
                detail::emit_info(ctx, "丢失河面视野，掉头寻河（累计 " + std::to_string(res.turnarounds) + " 次）");
                lost_streak = 0;
                nav_did_discrete_step = true;
            } else if (stick.walk_forward(1.0)) {
                commanded_walk = true;
                walk_angle = -VirtualJoystick::kPi * 0.5;
                walk_mag = 1.0;
            }
        }

        if (cfg.auto_jump && JumpPromptDetector::is_visible(fv, *ctx.mapper)) {
            (void)stick.tap_slot("jump_button", 0.04);
        }

        if (!prev_frame.empty() && (now - last_motion_t) >= 0.40) {
            if (coastal_scene_motion(prev_frame.view(), fv, side) < 1.8) {
                if (++stall_ticks >= 5) {
                    const auto rec = recover_from_accidental_dialogue(
                        ctx, &stick, 12.0, /*relock_pitch_after=*/true, &fv);
                    if (rec.was_blocked) {
                        last_dlg_check_t = ctx.clock->now_s();
                        last_pitch_t = last_dlg_check_t;
                        stall_ticks = 0;
                        prev_frame = {};
                        nav_trk.reset(last_dlg_check_t);
                        continue;
                    }
                    if (one_way) { res.message = "单程遇阻结束"; session_interrupted = true; break; }
                    (void)stick.step_move(VirtualJoystick::kPi * 0.5, 0.9, 0.65);
                    nav::record_kinematic_step(nav, VirtualJoystick::kPi * 0.5, 0.9, 0.65);
                    const double turn_dx = (side == OceanSide::Left) ? -240.0 : 240.0;
                    (void)stick.drag_camera(turn_dx, 0.0, 4, 0.015, false);
                    nav::record_cam_drag_yaw(nav, turn_dx);
                    side = (side == OceanSide::Left) ? OceanSide::Right : OceanSide::Left;
                    ++res.turnarounds;
                    detail::emit_info(ctx, "河岸遇阻掉头（累计 " + std::to_string(res.turnarounds) + " 次）");
                    stall_ticks = 0;
                    nav_did_discrete_step = true;
                }
            } else {
                stall_ticks = 0;
            }
            prev_frame = cap.value.clone();
            last_motion_t = now;
        } else if (prev_frame.empty()) {
            prev_frame = cap.value.clone();
            last_motion_t = now;
        }

        nav_trk.end_tick(stick, nav_did_discrete_step, commanded_walk, walk_angle, walk_mag,
                         std::move(cap.value), ctx.clock->now_s());
        ctx.clock->sleep_s(0.12);
    }

    nav_trk.flush_final(ctx.clock->now_s());
    stick.release_all();
    res.footprints_claimed = fp_state.total_claimed;
    append_radiant_summary(res);
    if (funnel.casts() > 0 || funnel.verify_rejects() > 0) {
        detail::emit_info(ctx, funnel.format_summary_cn(ctx.clock->now_s() - start_t));
    }
    const bool manual_stopped = ctx.should_stop() && !network_fatal_triggered;
    if (manual_stopped) {
        res.ok = false;
        res.interrupt_reason.clear();
        res.message = "已手动停止";
    } else if (res.message.empty()) {
        res.message = use_custom_stop ? "已达自定义最长时长" : "河流巡逻时长到期";
    }
    const std::string_view final_status =
        manual_stopped ? "stopped" : ((!res.ok || session_interrupted) ? "interrupted" : "completed");
    session_guard.finish(final_status,
                         (final_status == "interrupted") ? std::string_view(res.interrupt_reason) : std::string_view{});
    return res;
}

// ---- PetitBazaarBridgeFishing（星空街市绕桥钓鱼 + 被动 NavSession 接入 + 两帧竞争避让） ----

PatrolFishingResult run_bazaar_bridge_fishing(TaskContext& ctx, const PatrolFishingConfig& cfg) {
    PatrolFishingResult res{};
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper) {
        res.ok = false;
        res.message = "缺少必要依赖";
        return res;
    }
    RouteMetrics route_metrics(ctx, "PetitBazaarBridgeFishing");

    VirtualJoystick stick(*ctx.touch, *ctx.mapper, *ctx.clock);
    // S4 单一执行者停止保护：任意转镜/等待阶段命中 ctx.should_stop() 立即全触点释放并锁止，退出作用域自动解绑。
    struct ScopedStickStopProbe {
        VirtualJoystick& s;
        ScopedStickStopProbe(VirtualJoystick& stick_ref, const TaskContext& task_ctx) : s(stick_ref) {
            s.set_external_stop_probe([&task_ctx]() { return task_ctx.should_stop(); });
        }
        ~ScopedStickStopProbe() noexcept { s.set_external_stop_probe({}); }
    } stick_stop_probe(stick, ctx);
    VisionHysteresisGuard vision_hysteresis;
    vision_hysteresis.reset(ctx.clock->now_s());
    // 星空街市采用被动接入（allow_initial_map_open=false），绝不误开/污染家园岛缓存地图。
    nav::NavSession nav;
    nav::NavSessionOptions nav_opt{};
    nav_opt.use_cached_map = cfg.use_cached_map;
    nav_opt.island_id = cfg.island_id;
    nav_opt.allow_initial_map_open = false;
    (void)nav.try_attach(ctx, "bazaar_fishing", nav_opt);
    nav::NavIdleGuard nav_idle_guard{&nav};

    IlluminantCache illum(IlluminantCache::kDefaultRefreshIntervalS);
    const double start_t = ctx.clock->now_s();
    const double deadline = start_t + std::max(1.0, cfg.patrol_minutes * 60.0);
    const double s = std::max(0.25, ctx.mapper->scale());
    const Rect safe = ctx.mapper->safe_rect();
    const double center_x720 = (static_cast<double>(safe.w) * 0.5) / s;
    detail::emit_info(ctx, "开始星空街市绕桥钓鱼：时长=" +
                               std::to_string(static_cast<int>(std::lround(cfg.patrol_minutes))) +
                               "分钟，竞争避让=" + std::string(cfg.avoid_competition ? "开" : "关"));

    PatrolSessionStats session_stats{"bazaar_bridge_fishing", "bazaar_bridge", {}, start_t, 0, 0, 0};
    detail::NoCatchAlertTracker bazaar_no_catch_alert("bazaar_bridge_fishing", "bazaar_bridge");
    bazaar_no_catch_alert.start(start_t, route_metrics.paused_s());
    bool session_interrupted = false;
    bool network_fatal_triggered = false;
    detail::FishSessionMetricGuard session_guard(
        ctx, "bazaar_bridge_fishing", "bazaar_bridge", start_t, [&]() {
            detail::FishSessionEndMetric m{};
            m.interrupt_reason = res.interrupt_reason;
            m.casts = res.casts_attempted;
            m.catches = res.total_catches;
            m.radiant_catches = res.radiant_catches;
            m.new_catches = res.new_catches;
            m.red_events = res.red_events;
            m.eats = res.eat_attempts;
            m.escaped = session_stats.escaped;
            m.bite_timeouts = session_stats.bite_timeouts;
            m.reel_timeouts = session_stats.reel_timeouts;
            m.timeouts = session_stats.timeouts();
            return m;
        });
    session_stats.session_id = session_guard.session_id();

    int spot_idx = 0;
    int catches_at_spot = 0;
    int misses_at_spot = 0;
    double last_call_check_t = -1e9;
    double last_friend_popup_t = -1e9;
    double last_dlg_check_t = start_t;
    bool bazaar_rod_checked = false;
    NetworkReconnectGuard net_guard{};
    FishingFunnel funnel{};
    ScopedFishingFunnelBinding funnel_bind(&funnel, "bazaar");
    double bazaar_find_t0 = start_t;

    auto step_and_rec = [&](double angle, double mag, double dur) {
        auto navigation_timing = route_metrics.measure(RoutePhase::Navigation);
        const double nav_t0 = ctx.clock->now_s();
        (void)stick.step_move(angle, mag, dur);
        nav::record_kinematic_step(nav, angle, mag, dur);
        funnel.record_stage_s(FunnelStage::PatrolNav, std::max(0.0, ctx.clock->now_s() - nav_t0));
    };

    auto advance_spot = [&]() {
        stick.release_move();
        if (spot_idx == 0) {
            step_and_rec(0.0, 1.0, 1.8);
        } else if (spot_idx == 1) {
            step_and_rec(VirtualJoystick::kPi, 1.0, 0.9);
            step_and_rec(-VirtualJoystick::kPi * 0.5, 1.0, 2.2);
            (void)stick.drag_camera(360.0, 0.0, 6, 0.015, false);
            nav::record_cam_drag_yaw(nav, 360.0);
            step_and_rec(0.0, 1.0, 0.9);
        } else if (spot_idx == 2) {
            step_and_rec(VirtualJoystick::kPi, 1.0, 1.8);
        } else {
            step_and_rec(0.0, 1.0, 0.9);
            step_and_rec(-VirtualJoystick::kPi * 0.5, 1.0, 2.2);
            (void)stick.drag_camera(360.0, 0.0, 6, 0.015, false);
            nav::record_cam_drag_yaw(nav, 360.0);
            step_and_rec(VirtualJoystick::kPi, 1.0, 0.9);
        }
        spot_idx = (spot_idx + 1) % 4;
        catches_at_spot = 0;
        misses_at_spot = 0;
        ++res.turnarounds;
        if (nav.active()) nav.publish_state("bazaar_fishing", std::nullopt, {}, false);
        detail::emit_info(ctx, "切换至街市桥角点位 " + std::to_string(spot_idx + 1) + "/4（累计换点 " +
                                   std::to_string(res.turnarounds) + " 次）");
    };

    while (ctx.clock->now_s() < deadline && !ctx.should_stop()) {
        bazaar_no_catch_alert.sync_paused_total(route_metrics.paused_s());
        bazaar_no_catch_alert.tick(ctx, ctx.clock->now_s());
        if (cfg.max_catches > 0 && res.total_catches >= cfg.max_catches) {
            res.message = "已达目标上鱼数（" + std::to_string(res.total_catches) + " 条）";
            break;
        }
        if (nav.active()) {
            nav.poll_overrides();
            nav.publish_state("bazaar_fishing", std::nullopt, {}, false);
        }

        auto cap = ctx.frames->capture();
        if (!cap.ok()) { res.ok = false; res.message = "截屏失败: " + cap.error; break; }
        const ImageView fv = cap.value.view();
        const double now = ctx.clock->now_s();
        if (detail::dismiss_incoming_call_if_present(ctx, fv, last_call_check_t, 1.5) && !stick.is_multitouch()) {
            stick.release_move();
        }
        if (const auto nr = net_guard.check_throttled(
                ctx, fv, &stick, 2.0, /*require_visual_hint=*/true, /*unconditional_ocr_interval_s=*/8.0);
            !nr.ok_to_continue()) {
            res.ok = false;
            res.error_code = nr.error_code;
            if (nr.is_fatal()) {
                network_fatal_triggered = true;
                res.interrupt_reason = "network_fatal";
            }
            res.message = nr.error_code.empty() ? nr.message : ("[" + nr.error_code + "] " + nr.message);
            session_interrupted = true;
            break;
        } else if (nr.recovered()) {
            (void)lock_top_down_pitch(ctx, stick, 3);
            misses_at_spot = 0;
            continue;
        }
        if (detail::dismiss_friend_summary_if_present(ctx, fv, last_friend_popup_t, 1.2)) {
            stick.release_move();
            (void)lock_top_down_pitch(ctx, stick, 3);
            continue;
        }
        if ((now - last_dlg_check_t) >= 3.0) {
            last_dlg_check_t = now;
            const auto rec = recover_from_accidental_dialogue(ctx, &stick, 12.0, /*relock_pitch_after=*/true, &fv);
            if (rec.was_blocked) {
                continue;
            }
        }
        if (check_bag_full(ctx, fv)) {
            res.message = "背包已满或工具损坏，停止街市钓鱼";
            session_interrupted = true;
            detail::emit_warn(ctx, res.message);
            break;
        }
        if (!ensure_stamina_ok(ctx, stick, fv, cfg.auto_eat, res.eat_attempts)) {
            res.message = "体力不足且无法自动补食，停止街市钓鱼";
            session_interrupted = true;
            detail::emit_warn(ctx, res.message);
            break;
        }
        if (!bazaar_rod_checked) {
            bazaar_rod_checked = true;
            if (ctx.hud_probe && !ctx.hud_probe->is_rod_equipped(fv, *ctx.mapper)) {
                stick.release_move();
                detail::ensure_rod_equipped(ctx, fv);
                continue;
            }
        }

        double ratio = 0.0;
        const Image canal = segment_bazaar_canal(fv, &ratio);
        if (ratio < 0.04) {
            const auto nr = net_guard.check_and_recover(ctx, fv, &stick, /*require_visual_hint=*/false);
            if (!nr.ok_to_continue()) {
                res.ok = false;
                res.error_code = nr.error_code;
                if (nr.is_fatal()) {
                    network_fatal_triggered = true;
                    res.interrupt_reason = "network_fatal";
                }
                res.message = nr.error_code.empty() ? nr.message : ("[" + nr.error_code + "] " + nr.message);
                session_interrupted = true;
                break;
            }
            if (nr.recovered()) {
                (void)lock_top_down_pitch(ctx, stick, 3);
                misses_at_spot = 0;
                continue;
            }
            advance_spot();
            continue;
        }

        if (cfg.avoid_competition && detail::two_frame_competitor_check(ctx, fv, canal.view(), 0.11)) {
            ++res.competitor_switches;
            detail::emit_warn(ctx, "检测到同侧河道有其他玩家下竿，换点避让（累计 " +
                                       std::to_string(res.competitor_switches) + " 次）");
            advance_spot();
            continue;
        }

        const FishDetectorOnnx* bazaar_fish_ai =
            (cfg.use_onnx && ctx.coastal_ai != nullptr && ctx.coastal_ai->fish.ready())
                ? &ctx.coastal_ai->fish
                : nullptr;
        auto search_timing = route_metrics.measure(RoutePhase::FishSearch);
        const double bazaar_det_t0 = ctx.clock->now_s();
        const auto fishes = detect_bazaar_canal_fish(fv, *ctx.mapper,
                                                     ctx.fish_detector, cfg.use_onnx, bazaar_fish_ai);
        const double bazaar_det_s = std::max(0.0, ctx.clock->now_s() - bazaar_det_t0);
        funnel.record_stage_s(FunnelStage::Recognition, bazaar_det_s);
        search_timing.finish();
        std::optional<FishShadow> chosen;
        for (const auto& f : fishes) {
            const double x720 = 640.0 + ((f.cx - safe.x) / s - center_x720);
            const double y720 = (f.cy - safe.y) / s;
            if (bazaar_cast_ellipse_ratio(x720, y720) <= 1.12 &&
                std::hypot(x720 - 640.0, y720 - 445.0) <= 540.0) {
                chosen = f;
                break;
            }
        }
        if (!chosen.has_value()) {
            if (++misses_at_spot >= 3) advance_spot();
            else ctx.clock->sleep_s(0.25);
            continue;
        }

        const double bazaar_find_s = std::max(0.0, ctx.clock->now_s() - bazaar_find_t0);
        funnel.record_stage_s(FunnelStage::FindFish, bazaar_find_s);
        PETIT_DBG_LOG(ctx, "[TELEM][FIND] algo=bazaar find_ms=" +
                               std::to_string(static_cast<int>(std::lround(bazaar_find_s * 1000.0))) +
                               " det_ms=" +
                               std::to_string(static_cast<int>(std::lround(bazaar_det_s * 1000.0))) +
                               " xy=(" + std::to_string(chosen->cx) + "," + std::to_string(chosen->cy) + ")");
        res.fish_sighted += static_cast<int>(fishes.size());
        const double x720 = 640.0 + ((chosen->cx - safe.x) / s - center_x720);
        const double y720 = (chosen->cy - safe.y) / s;
        if (bazaar_cast_ellipse_ratio(x720, y720) > 0.95 && std::abs(x720 - 640.0) > 165.0) {
            step_and_rec((x720 > 640.0) ? 0.0 : VirtualJoystick::kPi, 0.8, 0.30);
        }
        if (nav.active()) nav.publish_state("fishing", std::nullopt, {}, false);

        FishShadow bazaar_target = *chosen;
        auto reacquire_fn = [&](const ImageView& rf) {
            return detect_bazaar_canal_fish(rf, *ctx.mapper, ctx.fish_detector, cfg.use_onnx,
                                            bazaar_fish_ai);
        };
        double bazaar_aim_cam_dx = 0.0;
        stick.release_camera(TouchReleaseReason::Interact);
        stick.release_move(TouchReleaseReason::Interact);
        center_camera_on_fish(ctx, stick, bazaar_target, reacquire_fn, bazaar_aim_cam_dx,
                              /*max_total_cam_dx=*/280.0, /*max_iters=*/2, cfg.cast_strategy);
        const double bazaar_cycle_t0 = ctx.clock->now_s();
        const int b_casts_before = res.casts_attempted;
        const auto f_res = attempt_fish_with_stamina_retry(
            ctx, stick, cfg, illum, res, last_call_check_t, bazaar_target,
            /*strict_hit=*/(ctx.vision && ctx.vision->bobber.has_templates()),
            /*cancel_down=*/true, OceanSide::None, reacquire_fn,
            cfg.avoid_competition, canal.view(), 1e18, &bazaar_aim_cam_dx,
            {}, {}, {}, &session_stats);
        const int b_delta_casts = std::max(0, res.casts_attempted - b_casts_before);
        for (int dc = 0; dc < b_delta_casts; ++dc) funnel.record_cast();
        if (f_res == FishAttemptResult::Caught) {
            funnel.record_catch();
            bazaar_no_catch_alert.sync_paused_total(route_metrics.paused_s());
            bazaar_no_catch_alert.on_catch(ctx, ctx.clock->now_s());
        }
        else if (f_res == FishAttemptResult::CastRejected) funnel.record_verify_reject();
        const double bazaar_cycle_s = std::max(0.0, ctx.clock->now_s() - bazaar_cycle_t0);
        funnel.record_stage_s(FunnelStage::Cycle, bazaar_cycle_s);
        PETIT_DBG_LOG(ctx, "[TELEM][CYCLE] algo=bazaar outcome=" +
                               std::string(f_res == FishAttemptResult::Caught ? "caught"
                                           : (f_res == FishAttemptResult::CastRejected ? "rejected" : "miss")) +
                               " total_ms=" +
                               std::to_string(static_cast<int>(std::lround(bazaar_cycle_s * 1000.0))) +
                               " casts=" + std::to_string(b_delta_casts));
        bazaar_find_t0 = ctx.clock->now_s();
        if (!ctx.should_stop() && std::abs(bazaar_aim_cam_dx) >= 15.0) {
            (void)stick.drag_camera(-bazaar_aim_cam_dx, 0.0, 6, 0.022, /*resume_move=*/false);
        }
        if (f_res == FishAttemptResult::CompetitorAborted) {
            ++res.competitor_switches;
            detail::emit_warn(ctx, "瞄准中检测到竞争玩家浮漂，已取消抛竿并换点（累计 " +
                                       std::to_string(res.competitor_switches) + " 次）");
            advance_spot();
            continue;
        }
        if (f_res == FishAttemptResult::StaminaStop) {
            res.message = "街市钓鱼体力耗尽且无法自动补食，安全停止";
            session_interrupted = true;
            detail::emit_warn(ctx, res.message);
            break;
        }
        if (f_res == FishAttemptResult::Aborted) {
            if (!res.ok || (!ctx.should_stop() && ctx.clock->now_s() < deadline)) {
                session_interrupted = true;
            }
            break;
        }
        if (f_res == FishAttemptResult::Caught) {
            ++catches_at_spot;
            misses_at_spot = 0;
            if (nav.active()) nav.notify_event_completed();
        } else {
            ++misses_at_spot;
        }

        if ((cfg.max_catches > 0 && res.total_catches >= cfg.max_catches) || ctx.clock->now_s() >= deadline) {
            break;
        }

        if (catches_at_spot >= 8 || misses_at_spot >= 3) {
            advance_spot();
        }
    }

    stick.release_all();
    append_radiant_summary(res);
    if (res.casts_attempted > 0 || res.total_catches > 0) {
        detail::emit_info(ctx, funnel.format_summary_cn(ctx.clock->now_s() - start_t));
    }
    const bool manual_stopped = ctx.should_stop() && !network_fatal_triggered;
    if (manual_stopped) {
        res.ok = false;
        res.interrupt_reason.clear();
        res.message = "已手动停止";
    } else if (res.message.empty()) {
        res.message = "街市绕桥钓鱼时长到期";
    }
    const std::string_view final_status =
        manual_stopped ? "stopped" : ((!res.ok || session_interrupted) ? "interrupted" : "completed");
    session_guard.finish(final_status,
                         (final_status == "interrupted") ? std::string_view(res.interrupt_reason) : std::string_view{});
    return res;
}

detail::PondReelOutcome detail::reel_pond_cast(TaskContext& ctx,
                                               const PatrolFishingConfig& cfg,
                                               IlluminantCache& illuminant,
                                               PatrolFishingResult& result,
                                               double& last_call_check_s,
                                               double deadline,
                                               Point bobber,
                                               bool gold,
                                               const std::string& session_id,
                                               double session_start_s,
                                               int& escaped,
                                               int& timeouts,
                                               bool already_bitten,
                                               bool allow_visual_toast_fallback,
                                               double max_post_wait_s,
                                               bool fast_bite) {
    PatrolSessionStats stats{
        "PetitInlandLakeFishing", "pond", session_id, session_start_s,
        escaped, result.bite_timeouts, result.reel_timeouts,
    };
    const auto outcome = run_one_bite_and_reel(ctx, cfg, illuminant, result, last_call_check_s,
                                               nullptr, deadline, bobber, &stats, gold, true, already_bitten,
                                               allow_visual_toast_fallback, max_post_wait_s, fast_bite);
    escaped = stats.escaped;
    timeouts = stats.timeouts();
    switch (outcome) {
    case CastReelOutcome::Caught: return PondReelOutcome::Caught;
    case CastReelOutcome::StaminaExhausted: return PondReelOutcome::Stamina;
    case CastReelOutcome::Stopped: return PondReelOutcome::Stopped;
    case CastReelOutcome::CaptureFailed: return PondReelOutcome::CaptureFailed;
    case CastReelOutcome::Miss:
    case CastReelOutcome::Escaped:
    case CastReelOutcome::CastRejected: return PondReelOutcome::Miss;
    }
    return PondReelOutcome::CaptureFailed;
}

} // namespace petit
