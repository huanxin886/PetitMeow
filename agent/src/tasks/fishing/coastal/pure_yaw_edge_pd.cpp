#include "petit/coastal/smooth_turn_servo.hpp"

#include <algorithm>
#include <cmath>

namespace petit::coastal {

void PureYawEdgePDController::reset() noexcept {
    prev_side_ = OceanSide::None;
    initialized_ = false;
    ema_deep_oc_ = 0.0;
    ema_aw_ = 0.0;
    prev_aw_ = 0.0;
    prev_bearing_deg_ = 0.0;
    prev_db_dt_ = 0.0;
    prev_yaw_dx_ = 0.0;
    wall_pivot_streak_ = 0;
}

PureYawEdgePDOutput PureYawEdgePDController::step(const PureYawEdgePDInput& in) noexcept {
    PureYawEdgePDOutput out{};
    if (in.ocean_side == OceanSide::None) {
        reset();
        return out;
    }
    if (prev_side_ != in.ocean_side) {
        reset();
        prev_side_ = in.ocean_side;
    }

    const double sea_sign = (in.ocean_side == OceanSide::Left) ? -1.0 : 1.0;
    const double dt_s = std::clamp(in.dt_s, 0.04, 0.50);
    const double raw_deep = std::clamp(in.raw_deep_ocean_ratio, 0.0, 1.0);
    const double raw_aw = std::clamp(in.raw_ahead_water_ratio, 0.0, 1.0);
    const double b_raw = std::clamp(in.contour_bearing_deg, -135.0, 135.0);
    const double pb = std::clamp(in.preview_bearing_deg, -135.0, 135.0);

    const bool fresh_window = (!initialized_ || dt_s >= 0.35);
    if (fresh_window) {
        ema_deep_oc_ = raw_deep;
        ema_aw_ = raw_aw;
        prev_aw_ = raw_aw;
        prev_bearing_deg_ = b_raw;
        prev_db_dt_ = 0.0;
        prev_yaw_dx_ = 0.0;
        wall_pivot_streak_ = 0;
    } else {
        ema_deep_oc_ = 0.55 * raw_deep + 0.45 * ema_deep_oc_;
        ema_aw_ = 0.60 * raw_aw + 0.40 * ema_aw_;
    }

    // 1. 连续预瞄混合：深海充足 (>=25%) 且远距预瞄发现前方 90° 内弯 (pb 向陆 >24°) 时，
    //    平滑线性混入最多 38% 远距预瞄，提前 1~1.5s 柔和入弯（无布尔跳变）。
    double w_pb = 0.0;
    const double pb_inland_deg = -pb * sea_sign;
    if (raw_deep >= 0.25 && pb_inland_deg > 24.0) {
        w_pb = std::clamp((pb_inland_deg - 24.0) / 36.0, 0.0, 1.0) * 0.38;
    }
    const double b_eff = (1.0 - w_pb) * b_raw + w_pb * pb;

    // 2. 航向跟踪 PD 项（向海/向陆对称，保证 90° 内弯有足够转向速率；过零反号自动降增益防 S 形）。
    const bool zero_crossed = (!fresh_window) && (prev_bearing_deg_ * b_eff < 0.0) &&
                              (std::abs(prev_bearing_deg_) < 40.0);
    const double kp_b = zero_crossed ? cfg_.kp_reverse : cfg_.kp_heading;
    double db_dt_filt = 0.0;
    double d_heading = 0.0;
    if (!fresh_window && !zero_crossed) {
        const double raw_db_dt = std::clamp((b_eff - prev_bearing_deg_) / dt_s, -180.0, 180.0);
        db_dt_filt = 0.50 * raw_db_dt + 0.50 * prev_db_dt_;
        d_heading = std::clamp(cfg_.kd_heading * db_dt_filt, -10.0, 10.0);
    }
    const double u_heading = kp_b * b_eff + d_heading;

    // 3. 深海边缘碰撞排斥 PD 项：正前方深海超过安全阈值 aw_safe (0.18) 即产生连续光滑向陆排斥，
    //    逼近速率越快 D 项越强，直接沿深海碰撞体切线滑出 90° 直角。
    double u_collide = 0.0;
    double d_collide = 0.0;
    const bool has_sea_wall_risk = (raw_deep >= 0.22) || (raw_aw >= 0.45);
    if (has_sea_wall_risk && raw_aw > cfg_.aw_safe) {
        const double pen = raw_aw - cfg_.aw_safe;
        const double aw_rate = fresh_window ? 0.0 : std::clamp((raw_aw - prev_aw_) / dt_s, 0.0, 2.0);
        const double feet_pen = std::max(0.0, in.feet_water_ratio - 0.35);
        d_collide = -sea_sign * (cfg_.kd_collide * aw_rate);
        const double collide_mag = std::clamp(
            cfg_.kp_collide * pen + cfg_.kd_collide * aw_rate + 18.0 * feet_pen,
            0.0, cfg_.max_collide_px);
        u_collide = -sea_sign * collide_mag;
    }

    // 4. 贴岸距离 P 项 + 低海回归 + 内陆草/雪软势场（统一乘以碰撞衰减系数 w_safe）：
    //    一旦正前方深海逼近 (aw >= 0.32)，w_safe 平滑衰减为 0，数学上 100% 杜绝窄滩边角草把人按进深海墙！
    const double w_safe = std::clamp(1.0 - raw_aw / 0.32, 0.0, 1.0);
    const bool on_dry_sand = (in.tidal_ratio < 0.12);
    const double d_excess =
        on_dry_sand ? std::max(0.0, in.ctrl_ocean_dist_px - cfg_.target_dist_px - cfg_.dist_deadband_px) : 0.0;
    const double u_dist = sea_sign * w_safe * std::clamp(cfg_.kp_dist * d_excess, 0.0, 32.0);

    const double oc_short = std::max(0.0, 0.24 - raw_deep);
    const double u_ocean = sea_sign * w_safe * std::clamp(oc_short * 165.0, 0.0, 34.0);

    const double grass_ex = std::max(0.0, in.inland_grass_ratio - 0.05);
    const double snow_ex = std::max(0.0, in.inland_snow_ratio - 0.10);
    const double u_grass_soft =
        sea_sign * w_safe * std::clamp(grass_ex * 190.0 + snow_ex * 120.0, 0.0, 36.0);

    // 5. 单通道连续求和 + 舒适直道零滑屏 + 低深海无水墙防甩海保护。
    const bool in_comfort_band =
        (std::abs(b_eff) <= cfg_.bearing_deadband_deg) &&
        (raw_aw < cfg_.aw_safe) &&
        (in.dist_to_lane_px <= cfg_.lane_comfort_hi_px) &&
        (std::abs(u_dist) < 1e-6) &&
        (std::abs(u_ocean) < 1e-6) &&
        (std::abs(u_grass_soft) < 3.0);

    double target_yaw = 0.0;
    if (!in_comfort_band) {
        target_yaw = u_heading + u_collide + u_dist + u_ocean + u_grass_soft;
        // 低深海 (<24%) 且前方无水墙 (<22%) 时，绝不放行净向陆甩镜把海面甩出视野。
        if (raw_deep < 0.24 && raw_aw < 0.22 && (target_yaw * sea_sign < 0.0)) {
            target_yaw = 0.0;
        }
        target_yaw = std::clamp(target_yaw, -cfg_.max_step_px, cfg_.max_step_px);
    }

    const bool urgent =
        (std::abs(u_collide) >= 12.0) || (std::abs(b_eff) >= 35.0) ||
        (std::abs(u_ocean) >= 12.0) || (std::abs(u_grass_soft) >= 12.0);

    // 6. 极端贴脸 90° 深海墙原地转出判定（对齐 PC _contour_2d_steer_step need_pivot）：
    //    常规 90° 弯靠预瞄+P/PD 不断触一次滑过；仅连续 2 拍贴脸撞墙才短暂松杆原地甩出直角。
    const bool wall_pinned_now =
        (raw_aw >= cfg_.pivot_aw_thr) &&
        ((-b_eff * sea_sign >= cfg_.pivot_bearing_deg) || raw_aw >= 0.68);
    if (wall_pinned_now) {
        ++wall_pivot_streak_;
    } else if (raw_aw < 0.42 && (-b_eff * sea_sign < 42.0)) {
        wall_pivot_streak_ = 0;
    }
    const bool need_pivot = (wall_pivot_streak_ >= std::max(1, cfg_.pivot_confirm_ticks));

    // 7. 轻量输出平滑 + 死区释放右手触点（反号清惯性）。
    double cmd = 0.0;
    if (std::abs(target_yaw) < cfg_.deadband_px) {
        prev_yaw_dx_ = 0.0;
        cmd = 0.0;
    } else {
        if (target_yaw * prev_yaw_dx_ < 0.0) {
            prev_yaw_dx_ = 0.0;
        }
        const double alpha = (urgent || need_pivot) ? 0.78 : 0.62;
        cmd = alpha * target_yaw + (1.0 - alpha) * prev_yaw_dx_;
        prev_yaw_dx_ = cmd;
        if (std::abs(cmd) < cfg_.deadband_px) {
            cmd = 0.0;
        }
    }

    prev_aw_ = raw_aw;
    prev_bearing_deg_ = b_eff;
    prev_db_dt_ = db_dt_filt;
    initialized_ = true;

    out.yaw_dx_px = cmd;
    out.composite_err_px = b_eff;
    out.d_term_px = d_heading + d_collide;
    out.ema_deep_oc = ema_deep_oc_;
    out.ema_aw = ema_aw_;
    out.urgent = urgent;
    out.need_pivot = need_pivot;
    return out;
}

} // namespace petit::coastal
