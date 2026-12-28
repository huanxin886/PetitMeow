#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <optional>
#include <string_view>

#include "petit/common/math/angle.hpp"
#include "petit/common/text/ascii_str.hpp"

namespace petit {

// 统一钓鱼抛竿策略（8 选 1，默认 V034Classic）。
enum class CastStrategy {
    V034Classic = 0,        // 0.3.4 经典算法（默认）：轻转、柔靠、宽容实线确认、保留全部 P0 修复
    MobileRefined = 1,      // 移动微调：严格鱼心距离护栏、双次偏心收心与停滞重靠岸
    CenterRecheck = 2,      // 落点复核微调（上游 PR #229/#246）：零提前量 + 松手前无遮罩全帧复核与原地重锚
    FlickCast = 3,          // 直推快瞄（上游 PR #429/#905/#983）：首段跨距射线圆周直达 + 稳态观测 + 复核松手
    V037FastPrecise = 4,    // 0.3.7 极速精准（基于 0.3.4 + 甩枪阻尼首跳 + Astra 10b 在途补偿与可达性预判）
    V040Adaptive = 5,       // 4.0 全时段自适应（基于 0.3.7 分支：早/白/昏/夜全时段普适 + 更快收敛与干岸防误抛撤竿）
    AdaptiveFlick = 6,      // 甩狙 2.0（上游 PR #884/#905）：分轴独立校准 + 镜头补偿 + 近岸微移 + 可选运动预判
    IndependentReticle = 7, // 独立标定瞄准（上游 PR #887/#905/#937）：自动标定 + 8 方向可达椭圆与速度分档 + 40px 门禁
};

inline constexpr bool is_v037_or_newer(CastStrategy strategy) noexcept {
    return strategy == CastStrategy::V037FastPrecise || strategy == CastStrategy::V040Adaptive;
}

// 甩枪直达与落点复核的 720p 归一化算法常量（与上游 PR #229/#246/#429 对齐，保持旧策略兼容）。
inline constexpr double kCastDirectMinDist720 = 75.0;
inline constexpr double kCastDirectUncalibratedScale = 0.78;
inline constexpr double kCastDirectSettleS = 0.120;
inline constexpr double kCastDirectDriftPx720 = 8.0;
inline constexpr double kCastDirectSampleGapS = 0.030;
inline constexpr double kCastDirectSlowGapS = 0.065;
inline constexpr double kCastDirectMaxTravelError = 0.40;
inline constexpr double kCastVerifyRadius720 = 100.0;
inline constexpr double kCastRecheckDrift720 = 40.0;
inline constexpr double kCastTargetSnapRadius720 = 210.0;
inline constexpr double kCastCenterMinOffset720 = 28.0;
inline constexpr double kCastCenterMaxStepPx720 = 30.0;
inline constexpr double kCastCenterMaxFrac = 0.70;
inline constexpr double kCastCenterNudgeSleepS = 0.065;
inline constexpr double kCastCenterMinRemainS = 0.18;

// 甩狙 2.0 / 独立标定瞄准（上游 PR #884/#887/#896/#937/#983）720p 归一化算法常量。
inline constexpr double kAdaptiveDirectSettleS = 0.095;
inline constexpr double kAdaptiveDirectSampleGapS = 0.015;
inline constexpr double kAdaptiveDirectSlowGapS = 0.050;
inline constexpr double kAdaptiveVerifyRadius720 = 85.0;
inline constexpr double kAdaptiveCenterMinOffset720 = 17.0;
inline constexpr double kAdaptiveCenterMaxStepPx720 = 52.0;
inline constexpr double kAdaptiveCenterMaxFrac = 0.80;
inline constexpr double kAdaptiveCenterNudgeSleepS = 0.050;

// #712 196 点真机黄金标定常量（720P@240dpi & 1080P@280dpi）：
// - 抛竿单指摇杆真实圆心 (1132, 526)@720P（用户自定义校准配置仍最高优先）；
// - 摇杆饱和半径 R_max = 120px@720P，Anti-Windup 限幅 0.95*R_max = 114px@720P 防超拉撞墙回拉漂移；
// - 长按前静止门槛 >= 260ms 避开 Unity 250ms 判定防误滑屏转镜；
// - 身体锁定扇区 [173, 510]px × [ψ_body ± 55°]，中斜俯视 Y 压缩 0.86，按竿前身体预对准门禁 |Δθ| <= 45°；
// - t=0.30s 右下摇杆鲜红小球像素 >= 400*s² 提前 200-300ms 中止背海/朝陆无效起手。
inline constexpr double kCastStickCenterX720 = 1132.0;
inline constexpr double kCastStickCenterY720 = 526.0;
inline constexpr double kCastStickMaxRadius720 = 120.0;
inline constexpr double kCastStickAntiWindupRatio = 0.95;
inline constexpr double kCastStickAntiWindupRadius720 = kCastStickMaxRadius720 * kCastStickAntiWindupRatio; // 114.0
inline constexpr int kCastHoldBeforeDragMs = 260;
inline constexpr double kCastHoldBeforeDragS = 0.260;
inline constexpr double kReticleMinDist720 = 173.0;
inline constexpr double kReticleDefaultDist720 = 318.0;
inline constexpr double kReticleMaxDist720 = 510.0;
inline constexpr double kReticleHalfSectorDeg = 55.0;
inline constexpr double kCastBodyPreAlignMaxDeg = 45.0;
inline constexpr double kCastPreAlignMinPushS = 0.10;
inline constexpr double kCastPreAlignMaxPushS = 0.18;
inline constexpr double kReticleMidObliqueYScale = 0.86;
inline constexpr double kReticleBaseRadialGain720 = 1.70;
inline constexpr double kReticleBaseInvGain720 = 0.58;
inline constexpr int kCastInvalidEarlyCheckMs = 300;
inline constexpr double kCastInvalidEarlyCheckS = 0.28;
inline constexpr double kCastRedKnobMinPixels720 = 400.0;

// 前向声明（实现与默认参数定义见 virtual_joystick.hpp/.cpp），避免 cast_strategy.hpp 引入重型触控头依赖。
int resolve_display_short_side(int frame_height, int explicit_short_side) noexcept;
int resolve_display_dpi(int frame_height, int explicit_dpi) noexcept;

// DPI 补偿抛竿摇杆逆映射增益 K_inv（手指 720p 位移 / 浮标 720p 误差）：
// 优先按真实物理短边（PETIT_DISPLAY_SHORT_SIDE > height > 720）与真实 DPI 缩放，
// 避免框架 display_short_side=720 缩放帧在 1080P@280dpi 下误算为 0.677 而非 0.451。
// K_inv = 0.58 * (dpi / 240.0) / (H_phys / 720.0) -> 720P@240dpi = 0.580, 1080P@280dpi = 0.451。
inline double reticle_inv_gain_720(int height, int dpi = 0) noexcept {
    const int eff_h = resolve_display_short_side(height, 0);
    const int eff_dpi = resolve_display_dpi(eff_h, dpi);
    const double k_inv =
        kReticleBaseInvGain720 * (static_cast<double>(eff_dpi) / 240.0) / (static_cast<double>(eff_h) / 720.0);
    return std::clamp(k_inv, 0.20, 1.00);
}

// 对应前向径向增益（浮标 720p 位移 / 手指 720p 位移 = 1 / K_inv）：720P≈1.72, 1080P≈2.22。
inline double reticle_radial_gain_720(int height, int dpi = 0) noexcept {
    return std::clamp(1.0 / reticle_inv_gain_720(height, dpi), 1.0, 5.0);
}

// 身体锁定抛竿扇区与朝向门禁评估结果。
struct ReticleSectorAssessment {
    double dist_720 = 0.0;                   // 俯视校正后的角色到鱼影距离（720p px）
    double fish_screen_deg = 0.0;            // 鱼影相对屏幕正上方的方位角（0=正上, +90=右, -90=左, ±180=正下）
    double heading_diff_deg = 0.0;           // θ_fish - ψ_body 折叠至 [-180, 180]
    bool in_distance_band = false;           // d ∈ [173, 510] px@720
    bool in_body_sector = false;             // |θ_fish - ψ_body| <= 55°
    bool needs_body_pre_align = false;       // |θ_fish - ψ_body| > 45°（须先短推左摇杆 0.08-0.12s 转身）
    double pre_align_push_s = 0.0;           // 预对准左摇杆短推时长（0.08-0.12s）
    double pre_align_stick_angle_rad = 0.0;  // 面向鱼影的左摇杆推角（atan2(dy, dx)）
};

inline ReticleSectorAssessment assess_cast_sector_and_facing(double dx_from_player_720,
                                                             double dy_from_player_720,
                                                             double body_heading_screen_deg = 0.0,
                                                             bool mid_oblique_pitch = false) noexcept {
    ReticleSectorAssessment out{};
    constexpr double kPiLocal = 3.14159265358979323846;
    const double dx = std::isfinite(dx_from_player_720) ? dx_from_player_720 : 0.0;
    const double dy = std::isfinite(dy_from_player_720) ? dy_from_player_720 : 0.0;
    // 中斜俯视纵向压缩系数 0.86：反除恢复等效平面纵距，避免中斜俯视下低估远鱼距离。
    const double eff_dy = mid_oblique_pitch ? (dy / kReticleMidObliqueYScale) : dy;
    out.dist_720 = std::hypot(dx, eff_dy);
    out.fish_screen_deg = std::atan2(dx, -dy) * (180.0 / kPiLocal);

    const double heading = std::isfinite(body_heading_screen_deg) ? body_heading_screen_deg : 0.0;
    const double diff = common::angle_diff_deg(out.fish_screen_deg, heading);
    out.heading_diff_deg = diff;

    const double abs_diff = std::abs(diff);
    out.in_distance_band = (out.dist_720 >= kReticleMinDist720 && out.dist_720 <= kReticleMaxDist720);
    out.in_body_sector = (abs_diff <= kReticleHalfSectorDeg);
    out.needs_body_pre_align = (abs_diff > kCastBodyPreAlignMaxDeg);
    if (out.needs_body_pre_align) {
        const double t = std::clamp((abs_diff - kCastBodyPreAlignMaxDeg) / 90.0, 0.0, 1.0);
        out.pre_align_push_s = kCastPreAlignMinPushS + (kCastPreAlignMaxPushS - kCastPreAlignMinPushS) * t;
    }
    out.pre_align_stick_angle_rad = std::atan2(dy, dx);
    return out;
}

// Anti-Windup 防撞墙零点漂移增量闭环单步输出。
struct AntiWindupStickStep {
    double next_sx = 0.0;
    double next_sy = 0.0;
    double delta_sx = 0.0;
    double delta_sy = 0.0;
    double radius_720 = 0.0;
    bool saturated = false;
};

// DPI 补偿增量闭环 + Anti-Windup 硬限幅：
// Δtouch = clamp(K_inv * Δerr, step_max)，默认投影至 |touch - center| <= 0.95 * R_max（114px@720）
// 防 Delta-Drag 超拉撞墙回拉漂移；调用方显式传入全屏半径时按 [>0, 560px@720] 截断。
inline constexpr double kCastStickAntiWindupMaxOverrideRadius720 = 560.0;

inline AntiWindupStickStep compute_reticle_anti_windup_step(
    double cur_sx,
    double cur_sy,
    double err_x_720,
    double err_y_720,
    double k_inv_x,
    double k_inv_y,
    double step_max_720 = 24.0,
    double max_radius_720 = kCastStickAntiWindupRadius720) noexcept {
    AntiWindupStickStep out{};
    const double sx = std::isfinite(cur_sx) ? cur_sx : 0.0;
    const double sy = std::isfinite(cur_sy) ? cur_sy : 0.0;
    const double ex = std::isfinite(err_x_720) ? err_x_720 : 0.0;
    const double ey = std::isfinite(err_y_720) ? err_y_720 : 0.0;
    const double kx_inv = (std::isfinite(k_inv_x) && k_inv_x > 1e-4) ? std::clamp(k_inv_x, 0.10, 1.25) : kReticleBaseInvGain720;
    const double ky_inv = (std::isfinite(k_inv_y) && k_inv_y > 1e-4) ? std::clamp(k_inv_y, 0.10, 1.25) : kReticleBaseInvGain720;
    const double cap = (std::isfinite(step_max_720) && step_max_720 > 0.0) ? step_max_720 : 24.0;
    // 默认沿用 114px 防撞墙半径；允许调用方按全屏抛竿半径（如 420px@720p，上限 560px）显式覆盖，
    // 避免首跳越过 114px 后在收心微调或闭环修正时被强行倒拉回 114px 引发偏下空竿与来回画圈。
    const double max_r = (std::isfinite(max_radius_720) && max_radius_720 > 0.0)
                             ? std::min(max_radius_720, kCastStickAntiWindupMaxOverrideRadius720)
                             : kCastStickAntiWindupRadius720;

    const double vx = std::clamp(ex * kx_inv, -cap, cap);
    const double vy = std::clamp(ey * ky_inv, -cap, cap);
    const double qx = sx + vx;
    const double qy = sy + vy;
    const double q_len = std::hypot(qx, qy);

    if (q_len <= max_r) {
        out.next_sx = qx;
        out.next_sy = qy;
        out.delta_sx = vx;
        out.delta_sy = vy;
        out.radius_720 = q_len;
        out.saturated = false;
        return out;
    }

    out.saturated = true;
    const double a = vx * vx + vy * vy;
    const double b = sx * vx + sy * vy;
    const double c = sx * sx + sy * sy - max_r * max_r;
    const double p_len = std::hypot(sx, sy);
    if (p_len < max_r && a > 1e-9) {
        const double disc = std::max(0.0, b * b - a * c);
        const double t = std::clamp((-b + std::sqrt(disc)) / a, 0.0, 1.0);
        out.next_sx = sx + t * vx;
        out.next_sy = sy + t * vy;
    } else {
        const double k = max_r / std::max(1e-9, q_len);
        out.next_sx = qx * k;
        out.next_sy = qy * k;
    }
    out.delta_sx = out.next_sx - sx;
    out.delta_sy = out.next_sy - sy;
    out.radius_720 = std::hypot(out.next_sx, out.next_sy);
    return out;
}

// 统一抛竿对心转镜灵敏度（deg / 720p px 与 px / deg 互为倒数，杜绝策略表内多处割裂硬编码）。
struct CastCameraSensitivity {
    double deg_per_px = 0.215;
    double px_per_deg = 1.0 / 0.215;
    bool from_online_calib = false;
};

// 将有效水平转镜灵敏度（来自在线标定或 DPI 补偿默认值）封装为双向灵敏度对。
inline CastCameraSensitivity make_cast_camera_sensitivity(double deg_per_px_720,
                                                          bool from_online_calib = false) noexcept {
    const double dpp = (std::isfinite(deg_per_px_720) && deg_per_px_720 >= 0.08 && deg_per_px_720 <= 0.45)
                           ? deg_per_px_720
                           : 0.215;
    return CastCameraSensitivity{dpp, 1.0 / dpp, from_online_calib};
}

// 策略行为参数表：集中收口抛竿前对心、靠岸、闭环瞄准与咬钩收线差异。
struct CastStrategyProfile {
    CastStrategy strategy = CastStrategy::V034Classic;

    // 1. 抛竿前对心与靠岸（默认与 720P@240dpi 实测 0.215 deg/px720 对齐，运行期优先消费在线标定或 DPI 补偿值）
    double cam_px_per_deg = 1.0 / 0.215;
    double cam_deg_per_px = 0.215;
    double cam_max_step_dx = 240.0;
    double cam_min_step_dx = 18.0;
    double cam_center_tol_px = 90.0;
    double cam_min_dy_up = 40.0;
    double cam_face_align_dx = 60.0;
    double cam_step_sleep_s = 0.08;
    double cam_max_total_dx = 520.0;
    int cam_max_iters = 2;
    double clamp_retry_cam_max_total_dx = 560.0;
    int clamp_retry_cam_max_iters = 2;
    bool clamp_face_sector = false;
    double face_step_mag = 0.48;
    double face_step_dur_s = 0.09;
    double face_step_big_turn_dur_s = 0.09;
    double face_settle_s = 0.06;
    double approach_trigger_dist_720 = 330.0;
    double approach_ideal_dist_720 = 260.0;
    double reject_dist_720 = kReticleMaxDist720;
    double far_ahead_dist_720 = kReticleMaxDist720;
    double far_ahead_cy_720 = 195.0;
    double high_conf_instant_score = 0.42;
    bool recenter_after_approach = false;
    double recenter_post_dx_thresh = 52.0;
    double recenter_max_total_dx = 1200.0;
    int recenter_max_iters = 3;
    bool strict_sector_gate = false;
    bool skip_initial_onnx_vel_probe = false;
    bool cap_coastal_onnx_bite_timeout = false;

    // 2. 闭环瞄准与松手复核
    bool predictive_lead = true;
    bool direct_first_move = false;
    bool use_fixed_nominal_gain = false;
    bool fast_damped_first_jump = false;
    double fast_first_jump_min_dist_720 = 60.0;
    double fast_first_jump_frac = 0.85;
    double min_solid_conf = 0.55;
    double occluded_max_dist_720 = 56.0;
    bool require_real_fish_obs_for_occluded = false;
    double release_max_drift_720 = 16.0;
    double nudge_settle_s = 0.08;
    double release_max_dist_720 = 36.0;
    double micro_sweep_step_720 = 22.0;
    bool enable_reachability_precheck = false;
    bool disable_near_miss_probing = false;
    int fast_fish_miss_abort_ticks = 8;
    bool verify_fish_before_release = false;
    double loop_sleep_s = 0.12;
    bool enable_dist_stall_clamp = false;
    double motion_clamp_min_sent_720 = 12.0;
    bool enable_static_rock_fast_miss = false;
    bool require_ai_solid_dist_gate = false;
    bool strict_geometric_candidate = false;
    int max_solid_center_nudges = 1;
    double solid_nudge_min_edge_720 = 14.0;
    double solid_nudge_max_edge_720 = 110.0;
    double solid_nudge_cap_px_720 = 45.0;
    double solid_nudge_frac = 0.80;
    double solid_nudge_max_stick_step = 18.0;
    double solid_nudge_sleep_s = 0.10;

    // 3. 咬钩起手与收竿（已持钓竿可正常巡海移动，默认绝不在每次钓后打开工具栏收竿）
    bool reel_immediate_hold_on_bite = true;
    bool stow_rod_after_coastal_attempt = false;
    int post_cast_pitch_passes = 4;
};

inline constexpr const char* cast_strategy_to_string(CastStrategy strategy) noexcept {
    switch (strategy) {
    case CastStrategy::V034Classic: return "v034_classic";
    case CastStrategy::MobileRefined: return "mobile_refined";
    case CastStrategy::CenterRecheck: return "center_recheck";
    case CastStrategy::FlickCast: return "flick_cast";
    case CastStrategy::V037FastPrecise: return "v037_fast_precise";
    case CastStrategy::V040Adaptive: return "v040_adaptive";
    case CastStrategy::AdaptiveFlick: return "adaptive_flick";
    case CastStrategy::IndependentReticle: return "independent_reticle";
    }
    return "v034_classic";
}

// 解析抛竿策略枚举：默认严格比对 8 个小写标准名（供 S1 配置校验）；allow_normalize=true 时允许去首尾空白与大小写归一化。
inline bool try_parse_cast_strategy(std::string_view raw,
                                    CastStrategy& out,
                                    bool allow_normalize = false) noexcept {
    auto match_exact = [&](std::string_view s) noexcept -> bool {
        if (s == "v034_classic") {
            out = CastStrategy::V034Classic;
            return true;
        }
        if (s == "mobile_refined") {
            out = CastStrategy::MobileRefined;
            return true;
        }
        if (s == "center_recheck") {
            out = CastStrategy::CenterRecheck;
            return true;
        }
        if (s == "flick_cast") {
            out = CastStrategy::FlickCast;
            return true;
        }
        if (s == "v037_fast_precise") {
            out = CastStrategy::V037FastPrecise;
            return true;
        }
        if (s == "v040_adaptive") {
            out = CastStrategy::V040Adaptive;
            return true;
        }
        if (s == "adaptive_flick") {
            out = CastStrategy::AdaptiveFlick;
            return true;
        }
        if (s == "independent_reticle") {
            out = CastStrategy::IndependentReticle;
            return true;
        }
        return false;
    };

    if (!allow_normalize) {
        return match_exact(raw);
    }

    const std::string_view trimmed = common::trim_ascii_view(raw);
    const std::size_t len = trimmed.size();
    if (len == 0 || len >= 32) {
        return false;
    }
    char buf[32]{};
    for (std::size_t i = 0; i < len; ++i) {
        const unsigned char c = static_cast<unsigned char>(trimmed[i]);
        buf[i] = (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : static_cast<char>(c);
    }
    return match_exact(std::string_view(buf, len));
}

inline constexpr CastStrategyProfile resolve_cast_strategy_profile(CastStrategy strategy) noexcept {
    CastStrategyProfile p{};
    p.strategy = strategy;

    switch (strategy) {
    case CastStrategy::V034Classic:
        // 默认字段值即精确对齐 v0.3.4 (bde0de4) 参数
        return p;

    case CastStrategy::MobileRefined:
        p.cam_px_per_deg = 1.0 / 0.215;
        p.cam_deg_per_px = 0.215;
        p.cam_max_step_dx = 430.0;
        p.cam_min_step_dx = 16.0;
        p.cam_center_tol_px = 38.0;
        p.cam_min_dy_up = 55.0;
        p.cam_face_align_dx = 32.0;
        p.cam_step_sleep_s = 0.10;
        p.cam_max_total_dx = 1100.0;
        p.cam_max_iters = 4;
        p.clamp_retry_cam_max_total_dx = 1400.0;
        p.clamp_retry_cam_max_iters = 3;
        p.clamp_face_sector = true;
        p.face_step_mag = 0.95;
        p.face_step_dur_s = 0.16;
        p.face_step_big_turn_dur_s = 0.22;
        p.face_settle_s = 0.08;
        p.approach_trigger_dist_720 = 192.0;
        p.approach_ideal_dist_720 = 158.0;
        p.reject_dist_720 = 335.0;
        p.far_ahead_dist_720 = 335.0;
        p.far_ahead_cy_720 = 175.0;
        p.high_conf_instant_score = 0.34;
        p.recenter_after_approach = true;
        p.recenter_post_dx_thresh = 52.0;
        p.recenter_max_total_dx = 1200.0;
        p.recenter_max_iters = 3;
        p.strict_sector_gate = true;
        p.skip_initial_onnx_vel_probe = true;
        p.cap_coastal_onnx_bite_timeout = true;

        p.predictive_lead = true;
        p.direct_first_move = false;
        p.verify_fish_before_release = false;
        p.loop_sleep_s = 0.085;
        p.enable_dist_stall_clamp = true;
        p.motion_clamp_min_sent_720 = 10.0;
        p.enable_static_rock_fast_miss = true;
        p.require_ai_solid_dist_gate = true;
        p.strict_geometric_candidate = true;
        p.max_solid_center_nudges = 2;
        p.solid_nudge_min_edge_720 = 34.0;
        p.solid_nudge_max_edge_720 = 125.0;
        p.solid_nudge_cap_px_720 = 58.0;
        p.solid_nudge_frac = 0.85;
        p.solid_nudge_max_stick_step = 26.0;
        p.solid_nudge_sleep_s = 0.09;

        p.reel_immediate_hold_on_bite = false;
        p.stow_rod_after_coastal_attempt = false;
        p.post_cast_pitch_passes = 1;
        return p;

    case CastStrategy::CenterRecheck:
    case CastStrategy::FlickCast:
    case CastStrategy::AdaptiveFlick:
    case CastStrategy::IndependentReticle:
        p.cam_px_per_deg = 1.0 / 0.215;
        p.cam_deg_per_px = 0.215;
        p.cam_max_step_dx = 220.0;
        p.cam_min_step_dx = 16.0;
        p.cam_center_tol_px = 64.0;
        p.cam_min_dy_up = 45.0;
        p.cam_face_align_dx = 48.0;
        p.cam_step_sleep_s = 0.08;
        p.cam_max_total_dx = 720.0;
        p.cam_max_iters = 3;
        p.clamp_retry_cam_max_total_dx = 840.0;
        p.clamp_retry_cam_max_iters = 3;
        p.clamp_face_sector = true;
        p.face_step_mag = 0.55;
        p.face_step_dur_s = 0.10;
        p.face_step_big_turn_dur_s = 0.12;
        p.face_settle_s = 0.06;
        p.approach_trigger_dist_720 = 220.0;
        p.approach_ideal_dist_720 = 170.0;
        p.reject_dist_720 = 370.0;
        p.far_ahead_dist_720 = 370.0;
        p.far_ahead_cy_720 = 185.0;
        p.high_conf_instant_score = 0.34;
        p.recenter_after_approach = true;
        p.recenter_post_dx_thresh = 75.0;
        p.recenter_max_total_dx = 840.0;
        p.recenter_max_iters = 2;
        p.strict_sector_gate = false;
        p.skip_initial_onnx_vel_probe = true;
        p.cap_coastal_onnx_bite_timeout = false;

        p.predictive_lead = (strategy == CastStrategy::IndependentReticle);
        p.direct_first_move = (strategy == CastStrategy::FlickCast ||
                               strategy == CastStrategy::AdaptiveFlick ||
                               strategy == CastStrategy::IndependentReticle);
        p.verify_fish_before_release = true;
        if (strategy == CastStrategy::AdaptiveFlick || strategy == CastStrategy::IndependentReticle) {
            p.loop_sleep_s = (strategy == CastStrategy::AdaptiveFlick) ? 0.050 : 0.065;
            p.max_solid_center_nudges = (strategy == CastStrategy::IndependentReticle) ? 1 : 2;
            p.solid_nudge_min_edge_720 = kAdaptiveCenterMinOffset720;
            p.solid_nudge_max_edge_720 = kAdaptiveVerifyRadius720;
            p.solid_nudge_cap_px_720 = kAdaptiveCenterMaxStepPx720;
            p.solid_nudge_frac = kAdaptiveCenterMaxFrac;
            p.solid_nudge_sleep_s = kAdaptiveCenterNudgeSleepS;
        } else {
            p.loop_sleep_s = 0.085;
            p.max_solid_center_nudges = 1;
            p.solid_nudge_min_edge_720 = kCastCenterMinOffset720;
            p.solid_nudge_max_edge_720 = kCastVerifyRadius720;
            p.solid_nudge_cap_px_720 = kCastCenterMaxStepPx720;
            p.solid_nudge_frac = kCastCenterMaxFrac;
            p.solid_nudge_sleep_s = kCastCenterNudgeSleepS;
        }
        p.enable_dist_stall_clamp = false;
        p.motion_clamp_min_sent_720 = 12.0;
        p.enable_static_rock_fast_miss = false;
        p.require_ai_solid_dist_gate = false;
        p.strict_geometric_candidate = false;
        p.solid_nudge_max_stick_step = 24.0;

        p.reel_immediate_hold_on_bite = true;
        p.stow_rod_after_coastal_attempt = false;
        p.post_cast_pitch_passes = 3;
        return p;

    case CastStrategy::V037FastPrecise:
        // 0.3.7 极速精准：以 0.3.4 流畅底盘为基准，去除全局在线校准漂移与近距探测微调；
        // 见鱼即停（high_conf=0.34）+ 正前扇区 (|dx|<=145px) 零转镜零移步直抛 + 侧向大步单次转镜 (320px/95ms)
        // + 可达射程内 (<=275px) 零靠岸直抛 + 88% 阻尼首跳（>32px）+ 单竿分轴 EMA 增益自适应（兼容真机 ky≈0.62）
        // + 36ms 高频在途 FIFO 刹车 + 二次判定收心/惊鱼重锚 + 空水快撤，兼顾比电脑端更快更准的落点收敛。
        p.high_conf_instant_score = 0.48;
        p.cam_max_step_dx = 420.0;
        p.cam_center_tol_px = 95.0;
        p.cam_min_dy_up = 90.0;
        p.cam_face_align_dx = 95.0;
        p.cam_step_sleep_s = 0.090;
        p.cam_max_iters = 2;
        p.face_step_mag = 0.85;
        p.face_step_dur_s = 0.13;
        p.face_step_big_turn_dur_s = 0.16;
        p.face_settle_s = 0.12;
        p.approach_trigger_dist_720 = 285.0;
        p.approach_ideal_dist_720 = 235.0;
        p.far_ahead_dist_720 = 340.0;
        p.far_ahead_cy_720 = 175.0;
        p.cap_coastal_onnx_bite_timeout = true;

        p.predictive_lead = true;
        p.skip_initial_onnx_vel_probe = true;
        p.direct_first_move = false;
        p.use_fixed_nominal_gain = true;
        p.fast_damped_first_jump = true;
        p.fast_first_jump_min_dist_720 = 42.0;
        p.fast_first_jump_frac = 0.90;
        p.min_solid_conf = 0.48;
        p.occluded_max_dist_720 = 30.0;
        p.require_real_fish_obs_for_occluded = false;
        p.release_max_drift_720 = 22.0;
        p.nudge_settle_s = 0.045;
        p.release_max_dist_720 = 34.0;
        p.micro_sweep_step_720 = 22.0;
        p.enable_reachability_precheck = true;
        p.disable_near_miss_probing = true;
        p.fast_fish_miss_abort_ticks = 4;
        p.verify_fish_before_release = false;
        p.loop_sleep_s = 0.022;
        p.enable_dist_stall_clamp = false;
        p.motion_clamp_min_sent_720 = 12.0;
        p.enable_static_rock_fast_miss = true;
        p.require_ai_solid_dist_gate = false;
        p.strict_geometric_candidate = false;
        p.max_solid_center_nudges = 0;

        p.reel_immediate_hold_on_bite = true;
        p.stow_rod_after_coastal_attempt = false;
        p.post_cast_pitch_passes = 2;
        return p;

    case CastStrategy::V040Adaptive:
        // 4.0 全时段自适应（基于 0.3.7 极速精准独立分支）：
        // 1) 更低首跳门槛 (32px @ 92%) + 更短微调静置 (36ms) + 18ms 高频在途追踪，缩短 1-2 帧瞄准收敛；
        // 2) 全时段早/白/昏/夜按钮基线差分 + 暗夜低 V 红线放宽 + 340px 池塘可达包络与 4.0 干岸反向量撤竿。
        p.high_conf_instant_score = 0.42;
        p.cam_max_step_dx = 420.0;
        p.cam_center_tol_px = 95.0;
        p.cam_min_dy_up = 90.0;
        p.cam_face_align_dx = 95.0;
        p.cam_step_sleep_s = 0.085;
        p.cam_max_iters = 2;
        p.face_step_mag = 0.85;
        p.face_step_dur_s = 0.13;
        p.face_step_big_turn_dur_s = 0.16;
        p.face_settle_s = 0.11;
        p.approach_trigger_dist_720 = 335.0;
        p.approach_ideal_dist_720 = 260.0;
        p.far_ahead_dist_720 = 360.0;
        p.far_ahead_cy_720 = 135.0;
        p.cap_coastal_onnx_bite_timeout = true;

        p.predictive_lead = true;
        p.skip_initial_onnx_vel_probe = true;
        p.direct_first_move = false;
        p.use_fixed_nominal_gain = true;
        p.fast_damped_first_jump = true;
        p.fast_first_jump_min_dist_720 = 32.0;
        p.fast_first_jump_frac = 0.85;
        p.min_solid_conf = 0.46;
        p.occluded_max_dist_720 = 30.0;
        p.require_real_fish_obs_for_occluded = false;
        p.release_max_drift_720 = 20.0;
        p.nudge_settle_s = 0.036;
        p.release_max_dist_720 = 36.0;
        p.micro_sweep_step_720 = 10.0;
        p.enable_reachability_precheck = true;
        p.disable_near_miss_probing = true;
        p.fast_fish_miss_abort_ticks = 4;
        p.verify_fish_before_release = false;
        p.loop_sleep_s = 0.018;
        p.enable_dist_stall_clamp = false;
        p.motion_clamp_min_sent_720 = 12.0;
        p.enable_static_rock_fast_miss = true;
        p.require_ai_solid_dist_gate = false;
        p.strict_geometric_candidate = false;
        p.max_solid_center_nudges = 0;

        p.reel_immediate_hold_on_bite = true;
        p.stow_rod_after_coastal_attempt = false;
        p.post_cast_pitch_passes = 2;
        return p;
    }

    return p;
}

struct MobileFlickStickTarget {
    double next_sx = 0.0;
    double next_sy = 0.0;
    double delta_sx = 0.0;
    double delta_sy = 0.0;
    double scale_factor = 1.0;
    double ray_t = 1.0;
    bool boundary_clipped = false;
};

// 甩枪首段直达移动端映射（上游 PR #429 等效公式）：
// 绕过 deadbeat 单步 24dp 封顶直接按误差/增益计算直达增量（未校准时保守乘 0.78）；
// 当目标落点超出单指弹簧摇杆圆盘 R=max_r 时，使用射线 p + t*v 与圆 |x|=R 的正向交点保向裁剪，
// 避免在 p != (0,0) 时向原点径向缩放导致浮标轨迹偏航。
inline MobileFlickStickTarget compute_mobile_flick_stick_target(
    double sx,
    double sy,
    double ex_720,
    double ey_720,
    double kx,
    double ky,
    bool calibrated,
    double max_r = kCastStickAntiWindupRadius720) noexcept {
    MobileFlickStickTarget out{};
    const double safe_sx = std::isfinite(sx) ? sx : 0.0;
    const double safe_sy = std::isfinite(sy) ? sy : 0.0;
    const double safe_ex = std::isfinite(ex_720) ? ex_720 : 0.0;
    const double safe_ey = std::isfinite(ey_720) ? ey_720 : 0.0;
    const double safe_kx = (std::isfinite(kx) && kx >= 0.45) ? std::min(kx, 8.0) : 2.5;
    const double safe_ky = (std::isfinite(ky) && ky >= 0.45) ? std::min(ky, 8.0) : 2.5;
    const double safe_max_r = (std::isfinite(max_r) && max_r > 0.0) ? max_r : kCastStickAntiWindupRadius720;

    const double f = calibrated ? 1.0 : kCastDirectUncalibratedScale;
    const double vx = (safe_ex / safe_kx) * f;
    const double vy = (safe_ey / safe_ky) * f;
    out.scale_factor = f;

    const double qx = safe_sx + vx;
    const double qy = safe_sy + vy;
    const double q_len = std::hypot(qx, qy);
    if (q_len <= safe_max_r) {
        out.next_sx = qx;
        out.next_sy = qy;
        out.delta_sx = vx;
        out.delta_sy = vy;
        out.ray_t = 1.0;
        out.boundary_clipped = false;
        return out;
    }

    out.boundary_clipped = true;
    const double a = vx * vx + vy * vy;
    const double b = safe_sx * vx + safe_sy * vy;
    const double c = safe_sx * safe_sx + safe_sy * safe_sy - safe_max_r * safe_max_r;
    const double p_len = std::hypot(safe_sx, safe_sy);
    if (p_len < safe_max_r && a > 1e-9) {
        const double disc = std::max(0.0, b * b - a * c);
        const double t = std::clamp((-b + std::sqrt(disc)) / a, 0.0, 1.0);
        out.next_sx = safe_sx + t * vx;
        out.next_sy = safe_sy + t * vy;
        out.delta_sx = out.next_sx - safe_sx;
        out.delta_sy = out.next_sy - safe_sy;
        out.ray_t = t;
        return out;
    }

    // 兜底：起点已贴边或处于圆外时投影至安全圆周，防止越过取消区上沿。
    const double k = safe_max_r / std::max(1e-9, q_len);
    out.next_sx = qx * k;
    out.next_sy = qy * k;
    out.delta_sx = out.next_sx - safe_sx;
    out.delta_sy = out.next_sy - safe_sy;
    out.ray_t = 0.0;
    return out;
}

} // namespace petit
