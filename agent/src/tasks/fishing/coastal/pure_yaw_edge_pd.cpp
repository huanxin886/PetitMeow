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
    filt_bearing_deg_ = 0.0;
    prev_db_dt_ = 0.0;
    prev_yaw_dx_ = 0.0;
    wall_pivot_streak_ = 0;
    wall_escape_hold_s_ = 0.0;
}

PureYawEdgePDOutput PureYawEdgePDController::step(const PureYawEdgePDInput& in) noexcept {
    PureYawEdgePDOutput out{};
    if (in.ocean_side == OceanSide::None) {
        reset();
        return out;
    }
    if (prev_side_ != in.ocean_side) {
        const double preserved_hold = (prev_side_ == OceanSide::None) ? wall_escape_hold_s_ : 0.0;
        reset();
        prev_side_ = in.ocean_side;
        wall_escape_hold_s_ = preserved_hold;
    }

    const double sea_sign = (in.ocean_side == OceanSide::Left) ? -1.0 : 1.0;
    const double dt_s = std::clamp(in.dt_s, 0.04, 0.75);
    const double raw_deep = std::clamp(in.raw_deep_ocean_ratio, 0.0, 1.0);
    const double raw_aw = std::clamp(in.raw_ahead_water_ratio, 0.0, 1.0);
    const double b_raw = std::clamp(in.contour_bearing_deg, -135.0, 135.0);
    const double pb = std::clamp(in.preview_bearing_deg, -135.0, 135.0);

    // 1. 双向连续预瞄混合：
    //    - 内弯（pb 向陆 >22° 且深海 >=25%）：提前 1~1.5s 柔和入弯防撞深海墙；
    //    - 外弯凸角（pb 向海 >22° 且前方无深海墙）：高速巡航提前跟弯贴岸，防止沿切线飘上干沙滩丢海。
    double w_pb = 0.0;
    const double pb_inland_deg = -pb * sea_sign;
    const double pb_seaward_deg = pb * sea_sign;
    if (raw_deep >= 0.25 && pb_inland_deg > cfg_.preview_inland_min_deg) {
        w_pb = std::clamp((pb_inland_deg - cfg_.preview_inland_min_deg) / 36.0, 0.0, 1.0) *
               cfg_.preview_inland_max_weight;
    } else if (raw_aw < cfg_.aw_safe && pb_seaward_deg > cfg_.preview_seaward_min_deg) {
        w_pb = std::clamp((pb_seaward_deg - cfg_.preview_seaward_min_deg) / 38.0, 0.0, 1.0) *
               cfg_.preview_seaward_max_weight;
    }
    const double b_eff = (1.0 - w_pb) * b_raw + w_pb * pb;

    // dt_s 归一化一阶低通系数：消除手机端帧率抖动导致的滤波与微分增益漂移。
    auto lpf_alpha = [&](double tau_s) noexcept -> double {
        return 1.0 - std::exp(-dt_s / std::max(0.015, tau_s));
    };

    const bool fresh_window = (!initialized_ || dt_s >= cfg_.fresh_window_s);
    if (fresh_window) {
        ema_deep_oc_ = raw_deep;
        ema_aw_ = raw_aw;
        prev_aw_ = raw_aw;
        prev_bearing_deg_ = b_eff;
        filt_bearing_deg_ = b_eff;
        prev_db_dt_ = 0.0;
        prev_yaw_dx_ = 0.0;
        wall_pivot_streak_ = 0;
        if (dt_s >= cfg_.fresh_window_s) {
            wall_escape_hold_s_ = 0.0;
        }
    } else {
        wall_escape_hold_s_ = std::max(0.0, wall_escape_hold_s_ - dt_s);
        const double a_env = lpf_alpha(cfg_.env_filter_tau_s);
        ema_deep_oc_ = a_env * raw_deep + (1.0 - a_env) * ema_deep_oc_;
        ema_aw_ = a_env * raw_aw + (1.0 - a_env) * ema_aw_;
        const double a_b = lpf_alpha(cfg_.bearing_filter_tau_s);
        filt_bearing_deg_ = a_b * b_eff + (1.0 - a_b) * filt_bearing_deg_;
    }

    // 2. 航向跟踪 PD 项：
    //    - 对低通后的 filt_bearing_deg_ 差分并做 dt_s 归一化阻尼滤波，抑制分割单帧毛刺；
    //    - 过零反号时自动切换低增益 kp_reverse 并屏蔽同向助推微分脉冲，防止画龙振荡；
    //    - 舒适带边界 [deadband, deadband + 8°] 采用 C0 软斜坡过渡，消除 ±6.5° 硬开关微振。
    const bool zero_crossed = (!fresh_window) && (prev_bearing_deg_ * b_eff < 0.0) &&
                              (std::abs(prev_bearing_deg_) < 40.0);
    const double kp_b = zero_crossed ? cfg_.kp_reverse : cfg_.kp_heading;
    double db_dt_filt = 0.0;
    double d_heading = 0.0;
    if (!fresh_window) {
        const double raw_db_dt = std::clamp((filt_bearing_deg_ - prev_bearing_deg_) / dt_s, -160.0, 160.0);
        const double a_d = lpf_alpha(cfg_.deriv_filter_tau_s);
        db_dt_filt = a_d * raw_db_dt + (1.0 - a_d) * prev_db_dt_;
        d_heading = std::clamp(cfg_.kd_heading * db_dt_filt, -11.0, 11.0);
        if (zero_crossed && (d_heading * b_eff > 0.0)) {
            d_heading = 0.0;
        }
    }
    const double abs_b = std::abs(b_eff);
    double b_prop_soft = b_eff;
    if (abs_b <= cfg_.bearing_deadband_deg) {
        b_prop_soft = 0.0;
    } else {
        constexpr double kSoftRampDeg = 8.0;
        const double ramp_frac = std::clamp((abs_b - cfg_.bearing_deadband_deg) / kSoftRampDeg, 0.0, 1.0);
        const double subtracted = cfg_.bearing_deadband_deg * (1.0 - ramp_frac);
        b_prop_soft = std::copysign(std::max(0.0, abs_b - subtracted), b_eff);
    }
    const double u_heading_full = kp_b * b_eff + d_heading;
    const double u_heading_soft = kp_b * b_prop_soft + d_heading;

    // 3. 深海边缘碰撞排斥 PD 项：正前方深海超过安全阈值 aw_safe (0.18) 即产生连续光滑向陆排斥，
    //    逼近速率越快 D 项越强，直接沿深海碰撞体切线滑出 90° 直角；窄湾低深海 (>=16%) 或前水 >=26% 同样放行。
    double u_collide = 0.0;
    double d_collide = 0.0;
    const bool has_sea_wall_risk = (raw_deep >= 0.16) || (raw_aw >= 0.26);
    if (has_sea_wall_risk && raw_aw > cfg_.aw_safe) {
        const double pen = raw_aw - cfg_.aw_safe;
        const double aw_rate = fresh_window ? 0.0 : std::clamp((raw_aw - prev_aw_) / dt_s, 0.0, 2.0);
        const double feet_pen = std::max(0.0, in.feet_water_ratio - 0.35);
        d_collide = -sea_sign * (cfg_.kd_collide * aw_rate);
        const double collide_mag = std::clamp(
            cfg_.kp_collide * pen + cfg_.kd_collide * aw_rate + 18.0 * feet_pen,
            0.0, cfg_.max_collide_px);
        u_collide = -sea_sign * collide_mag;
        if (collide_mag >= 12.0 && cfg_.wall_escape_hold_s > 0.0) {
            wall_escape_hold_s_ = std::max(wall_escape_hold_s_, cfg_.wall_escape_hold_s);
        }
    }

    // 4. 贴岸距离 P 项 + 低海回归 + 内陆草/雪软势场（统一乘以碰撞衰减系数 w_safe 与过墙防回弹迟滞）：
    //    - 一旦正前方深海逼近 (aw >= 0.32)，w_safe 平滑衰减为 0，数学上杜绝窄滩边角草把人按进深海墙；
    //    - 宽浅滩 (tidal>=0.20) 角色本就涉水巡海，平滑放宽深海下限 (0.28->0.18) 与远岸草坡阈值 (0.05->0.16)，
    //      防止在凸半岛浅滩刚向右转清深海墙就被 u_ocean+u_grass 瞬间拉回左墙形成往复极限环；
    //    - 刚主动排斥深海墙后的短暂滑出窗 (wall_escape_hold_s_ > 0) 内，在海面仍清晰 (>=14%) 且草/雪安全时
    //      平滑衰减向海回拉，确保角色顺畅向前滑过海角顶点再恢复全额贴海。
    const double w_safe = std::clamp(1.0 - raw_aw / 0.32, 0.0, 1.0);
    const double tidal_blend = std::clamp((in.tidal_ratio - 0.15) / 0.20, 0.0, 1.0);
    const double tidal_grass_relief = (raw_deep >= 0.12) ? tidal_blend : 0.0;
    const bool escape_hysteresis_safe =
        (wall_escape_hold_s_ > 0.0) &&
        (raw_deep >= 0.14) &&
        (in.inland_grass_ratio < 0.22) &&
        (in.inland_snow_ratio < 0.28);
    const double escape_hold_frac =
        escape_hysteresis_safe
            ? std::clamp(wall_escape_hold_s_ / std::max(0.20, cfg_.wall_escape_hold_s), 0.0, 1.0)
            : 0.0;
    const double sea_pull_scale = 1.0 - 0.75 * escape_hold_frac;

    const bool on_dry_sand = (in.tidal_ratio < 0.12);
    const double d_excess =
        on_dry_sand ? std::max(0.0, in.ctrl_ocean_dist_px - cfg_.target_dist_px - cfg_.dist_deadband_px) : 0.0;
    const double u_dist = sea_sign * w_safe * sea_pull_scale * std::clamp(cfg_.kp_dist * d_excess, 0.0, 32.0);

    const double deep_target = 0.28 - 0.10 * tidal_blend;
    const double oc_short = std::max(0.0, deep_target - raw_deep);
    const double u_ocean = sea_sign * w_safe * sea_pull_scale * std::clamp(oc_short * 165.0, 0.0, 34.0);

    const double grass_start = 0.05 + 0.11 * tidal_grass_relief;
    const double grass_gain = 190.0 * (1.0 - 0.55 * tidal_grass_relief);
    const double grass_ex = std::max(0.0, in.inland_grass_ratio - grass_start);
    const double snow_ex = std::max(0.0, in.inland_snow_ratio - 0.10);
    const double u_grass_soft =
        sea_sign * w_safe * sea_pull_scale * std::clamp(grass_ex * grass_gain + snow_ex * 120.0, 0.0, 36.0);

    // 5. 单通道连续求和 + 舒适直道零滑屏 + 软死区防 ±6.5° 边界微振 + 低深海无水墙防甩海保护。
    const bool pure_heading_zone =
        (raw_aw < cfg_.aw_safe) &&
        (in.dist_to_lane_px <= cfg_.lane_comfort_hi_px) &&
        (std::abs(u_dist) < 1e-6) &&
        (std::abs(u_ocean) < 1e-6) &&
        (std::abs(u_grass_soft) < 3.0);
    const bool in_comfort_band =
        (std::abs(b_eff) <= cfg_.bearing_deadband_deg) && pure_heading_zone;

    double target_yaw = 0.0;
    if (!in_comfort_band) {
        const double u_heading = pure_heading_zone ? u_heading_soft : u_heading_full;
        target_yaw = u_heading + u_collide + u_dist + u_ocean + u_grass_soft;
        // 低深海且前方无水墙 (<22%) 时绝不放行净向陆甩镜把海面甩出视野；
        // 宽浅滩且草/雪安全时深海保护门限按 tidal_blend 平滑降至 15%，避免卡死在凸角无法跟弯。
        const double no_inland_kick_deep_thr =
            (in.inland_grass_ratio < 0.18 && in.inland_snow_ratio < 0.22)
                ? (0.24 - 0.09 * tidal_blend)
                : 0.24;
        if (raw_deep < no_inland_kick_deep_thr && raw_aw < 0.22 && (target_yaw * sea_sign < 0.0)) {
            target_yaw = 0.0;
        }
        // 过墙滑出初段限制急向海反拉，防止刚转清海角就被单帧回拉甩回原深海墙。
        if (escape_hold_frac > 0.35 && raw_deep >= 0.16 &&
            in.inland_grass_ratio < 0.20 && in.inland_snow_ratio < 0.25 &&
            (target_yaw * sea_sign > 8.0)) {
            target_yaw = sea_sign * 8.0;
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
    if (need_pivot && cfg_.wall_escape_hold_s > 0.0) {
        wall_escape_hold_s_ = std::max(wall_escape_hold_s_, cfg_.wall_escape_hold_s);
    }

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
    prev_bearing_deg_ = filt_bearing_deg_;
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
