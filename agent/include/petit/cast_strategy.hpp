#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <optional>
#include <string_view>

namespace petit {

// 统一钓鱼抛竿策略（4 选 1，默认 V034Classic）。
enum class CastStrategy {
    V034Classic = 0,   // 0.3.4 经典算法（默认）：轻转、柔靠、宽容实线确认、保留全部 P0 修复
    MobileRefined = 1, // 移动微调：严格鱼心距离护栏、双次偏心收心与停滞重靠岸
    CenterRecheck = 2, // 落点复核微调（上游 PR #229/#246）：零提前量 + 松手前无遮罩全帧复核与原地重锚
    FlickCast = 3,     // 甩枪直达（上游 PR #429 移动映射）：首段跨距射线圆周直达 + 稳态观测 + 复核松手
};

// 甩枪直达与落点复核的 720p 归一化算法常量（与上游 PR #229/#246/#429 对齐）。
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
    double approach_trigger_dist_720 = 245.0;
    double approach_ideal_dist_720 = 185.0;
    double reject_dist_720 = 400.0;
    double far_ahead_dist_720 = 400.0;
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

    // 3. 咬钩起手与收竿
    bool reel_immediate_hold_on_bite = true;
    bool stow_rod_after_coastal_attempt = true;
    int post_cast_pitch_passes = 4;
};

inline constexpr const char* cast_strategy_to_string(CastStrategy strategy) noexcept {
    switch (strategy) {
    case CastStrategy::V034Classic: return "v034_classic";
    case CastStrategy::MobileRefined: return "mobile_refined";
    case CastStrategy::CenterRecheck: return "center_recheck";
    case CastStrategy::FlickCast: return "flick_cast";
    }
    return "v034_classic";
}

// 解析抛竿策略枚举：默认严格比对 4 个小写标准名（供 S1 配置校验）；allow_normalize=true 时允许去首尾空白与大小写归一化。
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
        return false;
    };

    if (!allow_normalize) {
        return match_exact(raw);
    }

    std::size_t begin = 0;
    std::size_t end = raw.size();
    while (begin < end && (raw[begin] == ' ' || raw[begin] == '\t' || raw[begin] == '\r' || raw[begin] == '\n')) {
        ++begin;
    }
    while (end > begin && (raw[end - 1] == ' ' || raw[end - 1] == '\t' || raw[end - 1] == '\r' || raw[end - 1] == '\n')) {
        --end;
    }
    const std::size_t len = end - begin;
    if (len == 0 || len >= 32) {
        return false;
    }
    char buf[32]{};
    for (std::size_t i = 0; i < len; ++i) {
        const unsigned char c = static_cast<unsigned char>(raw[begin + i]);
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

        p.predictive_lead = false;
        p.direct_first_move = (strategy == CastStrategy::FlickCast);
        p.verify_fish_before_release = true;
        p.loop_sleep_s = 0.085;
        p.enable_dist_stall_clamp = false;
        p.motion_clamp_min_sent_720 = 12.0;
        p.enable_static_rock_fast_miss = false;
        p.require_ai_solid_dist_gate = false;
        p.strict_geometric_candidate = false;
        p.max_solid_center_nudges = 1;
        p.solid_nudge_min_edge_720 = kCastCenterMinOffset720;
        p.solid_nudge_max_edge_720 = kCastVerifyRadius720;
        p.solid_nudge_cap_px_720 = kCastCenterMaxStepPx720;
        p.solid_nudge_frac = kCastCenterMaxFrac;
        p.solid_nudge_max_stick_step = 24.0;
        p.solid_nudge_sleep_s = kCastCenterNudgeSleepS;

        p.reel_immediate_hold_on_bite = true;
        p.stow_rod_after_coastal_attempt = true;
        p.post_cast_pitch_passes = 3;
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
    double max_r = 85.0) noexcept {
    MobileFlickStickTarget out{};
    const double safe_sx = std::isfinite(sx) ? sx : 0.0;
    const double safe_sy = std::isfinite(sy) ? sy : 0.0;
    const double safe_ex = std::isfinite(ex_720) ? ex_720 : 0.0;
    const double safe_ey = std::isfinite(ey_720) ? ey_720 : 0.0;
    const double safe_kx = (std::isfinite(kx) && kx >= 1.0) ? std::min(kx, 8.0) : 2.5;
    const double safe_ky = (std::isfinite(ky) && ky >= 1.0) ? std::min(ky, 8.0) : 2.5;
    const double safe_max_r = (std::isfinite(max_r) && max_r > 0.0) ? max_r : 85.0;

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
