#include "aim_session.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <string>
#include <tuple>
#include <utility>

#include "petit/common/math/angle.hpp"
#include "petit/common/runtime/telemetry.hpp"

namespace petit {

namespace detail {

double reticle_deadbeat_axis(double stick_720, double err_720, double gain) {
    const double safe_gain = (std::isfinite(gain) && gain >= 1.0) ? std::min(gain, 8.0) : 2.5;
    const double dist = std::abs(err_720);
    const double cap = dist <= 10.0 ? 2.0 : dist <= 22.0 ? 4.0 : dist <= 40.0 ? 7.0
                     : dist <= 70.0 ? 12.0 : dist <= 120.0 ? 18.0 : 24.0;
    return stick_720 + std::clamp(err_720 / safe_gain, -cap, cap);
}

std::pair<double, double> reticle_deadbeat_vector_v037(
    double stick_x, double stick_y, double ex_720, double ey_720, double kx, double ky,
    bool gain_calibrated) {
    const double safe_kx = (std::isfinite(kx) && kx >= 0.6) ? std::min(kx, 8.0) : 2.5;
    const double safe_ky = (std::isfinite(ky) && ky >= 0.6) ? std::min(ky, 8.0) : 2.5;
    const double dist = std::hypot(ex_720, ey_720);
    if (dist < 1e-6) return {stick_x, stick_y};
    double dsx = ex_720 / safe_kx;
    double dsy = ey_720 / safe_ky;
    const double step_len = std::hypot(dsx, dsy);
    double cap = 0.0;
    if (gain_calibrated) {
        const double base_cap = dist <= 10.0 ? 3.5 : dist <= 22.0 ? 7.0 : dist <= 45.0 ? 13.0
                              : dist <= 85.0 ? 22.0 : dist <= 140.0 ? 30.0 : 38.0;
        const double screen_cap = dist <= 10.0 ? 7.0 : dist <= 22.0 ? 14.0 : dist <= 45.0 ? 28.0
                                : dist <= 85.0 ? 48.0 : dist <= 140.0 ? 68.0 : 84.0;
        const double eff_k = (step_len > 1e-6) ? (dist / step_len) : 2.0;
        cap = std::clamp(std::max(base_cap, screen_cap / std::max(0.65, eff_k)), base_cap, 44.0);
    } else {
        cap = dist <= 10.0 ? 2.5 : dist <= 22.0 ? 5.0 : dist <= 45.0 ? 10.0
            : dist <= 85.0 ? 16.0 : 24.0;
    }
    if (step_len > cap && step_len > 1e-9) {
        const double scale = cap / step_len;
        dsx *= scale;
        dsy *= scale;
    }
    return {stick_x + dsx, stick_y + dsy};
}

// 4.0 专用临界阻尼 2D 矢量控制器（杜绝纯 1.0 deadbeat 过冲与 2D 极限环画圈）：
// - <=4.5px 死区抗 YOLO 框微抖；
// - 分段阻尼（远段 0.85 / 中段 0.76 / 近段 0.62）；
// - 若检测到误差反向或大角度拐弯（extra_damp < 1.0），叠加额外收敛阻尼掐死绕鱼画圈。
std::pair<double, double> reticle_damped_vector_v040(
    double stick_x, double stick_y, double ex_720, double ey_720, double kx, double ky,
    bool gain_calibrated, double extra_damp = 1.0) {
    const double safe_kx = (std::isfinite(kx) && kx >= 0.65) ? std::min(kx, 8.0) : 2.5;
    const double safe_ky = (std::isfinite(ky) && ky >= 0.65) ? std::min(ky, 8.0) : 2.5;
    const double dist = std::hypot(ex_720, ey_720);
    if (dist <= 4.5) {
        return {stick_x, stick_y};
    }
    const double base_damp = (dist > 90.0) ? 0.85 : (dist > 35.0 ? 0.76 : 0.62);
    const double damp = std::clamp(base_damp * std::clamp(extra_damp, 0.35, 1.0), 0.25, 0.90);
    double dsx = (ex_720 * damp) / safe_kx;
    double dsy = (ey_720 * damp) / safe_ky;
    const double step_len = std::hypot(dsx, dsy);
    const double cap = gain_calibrated
        ? (dist <= 12.0 ? 3.0
           : dist <= 26.0 ? 6.5
           : dist <= 50.0 ? 12.5
           : dist <= 95.0 ? 21.0
           : dist <= 150.0 ? 38.0
           : 56.0)
        : (dist <= 12.0 ? 2.8
           : dist <= 26.0 ? 5.5
           : dist <= 50.0 ? 11.0
           : dist <= 95.0 ? 18.0
           : dist <= 150.0 ? 29.0
           : 42.0);
    if (step_len > cap && step_len > 1e-9) {
        const double scale = cap / step_len;
        dsx *= scale;
        dsy *= scale;
    }
    return {stick_x + dsx, stick_y + dsy};
}

std::pair<double, double> reticle_near_miss_offset(double dist_720, int miss_streak, int micro_idx) {
    if (dist_720 <= 12.0 || dist_720 > 32.0 || miss_streak < 3) return {0.0, 0.0};
    constexpr std::array<std::pair<double, double>, 8> kNearMissSearch = {{
        {5.0, 0.0}, {-5.0, 0.0}, {0.0, 5.0}, {0.0, -5.0},
        {4.0, 4.0}, {4.0, -4.0}, {-4.0, 4.0}, {-4.0, -4.0},
    }};
    return kNearMissSearch[static_cast<std::size_t>(micro_idx) % kNearMissSearch.size()];
}

} // namespace detail

namespace aim_internal {

bool AimSession::commit_stick_move(int ax, int ay, double ts) {
    const bool moved = (!authorize_release || !ctx.should_stop()) && ctx.touch->move(0, ax, ay);
    if (moved) {
        last_sent_dx = static_cast<double>(ax - cur_ax) / s;
        last_sent_dy = static_cast<double>(ay - cur_ay) / s;
        push_in_flight(last_sent_dx, last_sent_dy, ts);
        stick_x = static_cast<double>(ax - cast_pt.x) / s;
        stick_y = static_cast<double>(ay - cast_pt.y) / s;
        cur_ax = ax;
        cur_ay = ay;
        return true;
    }
    last_sent_dx = 0.0;
    last_sent_dy = 0.0;
    return false;
}

bool AimSession::try_commit_anti_windup_nudge(double err_dx_720, double err_dy_720, double kx, double ky,
                                              double max_step_720, double min_delta_720, double ts) {
    const AntiWindupStickStep aw = compute_reticle_anti_windup_step(
        stick_x, stick_y, err_dx_720, err_dy_720, 1.0 / kx, 1.0 / ky, max_step_720, max_stick_radius_720);
    if (min_delta_720 > 0.0 && std::hypot(aw.delta_sx, aw.delta_sy) < min_delta_720) return false;
    const int nax = std::clamp(static_cast<int>(std::lround(cast_pt.x + aw.next_sx * s)), drag_x0, drag_x1);
    const int nay = std::clamp(static_cast<int>(std::lround(cast_pt.y + aw.next_sy * s)), drag_y0, drag_y1);
    return commit_stick_move(nax, nay, ts);
}

AimFlow AimSession::run_steer_step(AimTickState& ts) {
    const BobberHit& bh = ts.bh;
    const double now = ts.now;
    const double d_body_720 = ts.d_body_720;
    const Point& active_bobber_center = ts.active_bobber_center;
    const double aim_tx = ts.aim_tx;
    const double aim_ty = ts.aim_ty;

    if (bh.state != last_logged_state || (now - last_ai_log_t) >= 0.50) {
        last_logged_state = bh.state;
        last_ai_log_t = now;
        const char* cls_str = bh.ai_used
            ? reticle_class_to_string(bh.ai_label)
            : (bh.state == BobberState::Red ? "red" : (bh.state == BobberState::Hit ? "solid" : "miss"));
        const int conf_pct = bh.ai_used
            ? static_cast<int>(std::lround(bh.ai_confidence * 100.0))
            : static_cast<int>(std::lround(std::clamp(bh.score, 0.0, 1.0) * 100.0));
        const char* prefix = (bh.state == BobberState::Hit) ? "抛竿圈已亮继续向鱼心微调 [" : "抛竿圈瞄准中 [";
        const double log_d_body_720 = std::hypot(
            static_cast<double>(active_bobber_center.x) - static_cast<double>(res.final_fish.x),
            static_cast<double>(active_bobber_center.y) - static_cast<double>(res.final_fish.y)) / s;
        const double log_d_ellip_720 = std::hypot(
            (static_cast<double>(active_bobber_center.x) - static_cast<double>(res.final_fish.x)) / s,
            ((static_cast<double>(active_bobber_center.y) - static_cast<double>(res.final_fish.y)) / s) * 1.35);
        detail::emit_info(ctx, std::string(prefix) + "reticle_cls=" + std::string(cls_str) +
                                   " conf=" + std::to_string(conf_pct) +
                                   "% dist=" + std::to_string(static_cast<int>(std::lround(log_d_body_720))) +
                                   "px ellip=" + std::to_string(static_cast<int>(std::lround(log_d_ellip_720))) +
                                   "px pos=(" + std::to_string(active_bobber_center.x) + "," + std::to_string(active_bobber_center.y) +
                                   ") body=(" + std::to_string(res.final_fish.x) + "," + std::to_string(res.final_fish.y) +
                                   ") v=(" + std::to_string(static_cast<int>(std::lround(prof.predictive_lead ? tracker.vx() : 0.0))) + "," +
                                   std::to_string(static_cast<int>(std::lround(prof.predictive_lead ? tracker.vy() : 0.0))) +
                                   ") -> aim=(" + std::to_string(static_cast<int>(std::lround(aim_tx))) + "," +
                                   std::to_string(static_cast<int>(std::lround(aim_ty))) + ")]");
    }

    double ex = (aim_tx - active_bobber_center.x) / s;
    double ey = (aim_ty - active_bobber_center.y) / s;
    const double dist = std::hypot(ex, ey);

    // FlickCast（PR #429/#536）首段直达甩枪：首次实时同步鱼影完成且距离 >75px 时绕过 24dp 步长限制。
    if (direct_pending && !first_live_snap) {
        direct_pending = false;
        if (bh.state != BobberState::Hit && dist > kCastDirectMinDist720) {
            const double direct_frac = reticle_aim_calib().direct_fraction(ex, ey);
            const MobileFlickStickTarget flick = compute_mobile_flick_stick_target(
                stick_x, stick_y, ex * direct_frac, ey * direct_frac,
                reticle_aim_calib().live_kx(), reticle_aim_calib().live_ky(),
                /*calibrated=*/true, max_stick_radius_720);
            const int raw_ax = static_cast<int>(std::lround(cast_pt.x + flick.next_sx * s));
            const int raw_ay = static_cast<int>(std::lround(cast_pt.y + flick.next_sy * s));
            const int ax = std::clamp(raw_ax, drag_x0, drag_x1);
            const int ay = std::clamp(raw_ay, drag_y0, drag_y1);
            if (commit_stick_move(ax, ay, now)) {
                direct_settling = true;
                direct_settle_samples = 0;
                direct_settle_prev_pt.reset();
                direct_settle_prev_gap_720.reset();
                direct_start_bobber = active_bobber_center;
                direct_target_pt = Point{
                    static_cast<int>(std::lround(aim_tx)),
                    static_cast<int>(std::lround(aim_ty)),
                };
                last_step_was_direct = true;
                last_step_boundary_clipped = flick.boundary_clipped || (ax != raw_ax) || (ay != raw_ay);
                reticle_aim_calib().record_trial_motion(/*is_direct=*/true, /*is_probing=*/false, /*is_retry=*/false);
                detail::emit_info(ctx, "甩枪首段直达 [dist=" + std::to_string(static_cast<int>(std::lround(dist))) +
                                           "px scale=" + std::to_string(static_cast<int>(std::lround(direct_frac * 100.0))) +
                                           "% stick=(" + std::to_string(static_cast<int>(std::lround(stick_x))) + "," +
                                           std::to_string(static_cast<int>(std::lround(stick_y))) + ")" +
                                           (flick.boundary_clipped ? " clipped" : "") + "]");
                pace_aim_tick(ts.iter_start_t, kCastDirectSettleS);
                return AimFlow::ContinueTick;
            }
        }
    }

    // #712/#727 V034Classic DPI 补偿首步直达 + Anti-Windup（按 max_stick_radius_720 * 0.85 上限限幅）。
    if (cast_strategy == CastStrategy::V034Classic && !v034_first_miss_jump_done &&
        bh.state == BobberState::Miss && dist > 95.0) {
        if (try_commit_anti_windup_nudge(
                ex * 0.85, ey * 0.85,
                std::max(1.0, reticle_aim_calib().live_kx()),
                std::max(1.0, reticle_aim_calib().live_ky()),
                max_stick_radius_720 * 0.85, 0.0, now)) {
            first_live_snap = false;
            v034_first_miss_jump_done = true;
            pace_aim_tick(ts.iter_start_t, prof.loop_sleep_s);
            return AimFlow::ContinueTick;
        }
    }

    // 0.3.7/4.0 极速精准：直接基于物理短边/DPI 归一化标称增益执行确定性阻尼首跳（>45px）。
    if (prof.fast_damped_first_jump && !fast_jump_done &&
        bh.state != BobberState::Red && bh.state != BobberState::Hit &&
        dist > prof.fast_first_jump_min_dist_720) {
        const double safe_kx = std::max(0.50, active_kx());
        const double safe_ky = std::max(0.50, active_ky());
        const double default_damped_frac = cast_gain_calibrated
            ? std::min(0.94, eff_v037_first_jump_frac + 0.06)
            : (v037_has_session_prior ? std::min(0.92, eff_v037_first_jump_frac + 0.04) : eff_v037_first_jump_frac);
        const double damped_frac = (hot.first_jump_frac_override >= 0.70)
            ? std::clamp(hot.first_jump_frac_override, 0.70, 0.99)
            : default_damped_frac;
        const MobileFlickStickTarget flick = compute_mobile_flick_stick_target(
            stick_x, stick_y, ex * damped_frac, ey * damped_frac,
            safe_kx, safe_ky, /*calibrated=*/true, max_stick_radius_720);
        const int raw_ax = static_cast<int>(std::lround(cast_pt.x + flick.next_sx * s));
        const int raw_ay = static_cast<int>(std::lround(cast_pt.y + flick.next_sy * s));
        const int ax = std::clamp(raw_ax, drag_x0, drag_x1);
        const int ay = std::clamp(raw_ay, drag_y0, drag_y1);
        bool moved = false;
        if (!authorize_release || !ctx.should_stop()) {
            if (std::hypot(stick_x, stick_y) < 4.0) {
                moved = move_stick_with_3step_ramp(ax, ay, 0.012);
            } else {
                moved = ctx.touch->move(0, ax, ay);
            }
        }
        if (moved) {
            fast_jump_done = true;
            fast_jump_ts = ctx.clock->now_s();
            if (telem.first_jump_ms < 0.0) {
                telem.first_jump_ms = std::max(0.0, (fast_jump_ts - telem.aim_started_s) * 1000.0);
                telem.init_dist_720 = dist;
            }
            first_live_snap = false;
            last_step_was_direct = true;
            last_step_boundary_clipped = flick.boundary_clipped || (ax != raw_ax) || (ay != raw_ay);
            fast_jump_was_clipped = last_step_boundary_clipped;
            if (last_step_boundary_clipped) v037_ever_clipped = true;
            if (use_online_calib) {
                reticle_aim_calib().record_trial_motion(/*is_direct=*/true, /*is_probing=*/false, /*is_retry=*/false);
            }
            last_sent_dx = static_cast<double>(ax - cur_ax) / s;
            last_sent_dy = static_cast<double>(ay - cur_ay) / s;
            push_in_flight(last_sent_dx, last_sent_dy, fast_jump_ts);
            stick_x = static_cast<double>(ax - cast_pt.x) / s;
            stick_y = static_cast<double>(ay - cast_pt.y) / s;
            cur_ax = ax;
            cur_ay = ay;
            detail::emit_info(ctx, "0.3.7直达首跳 [dist=" + std::to_string(static_cast<int>(std::lround(dist))) +
                                       "px scale=" + std::to_string(static_cast<int>(std::lround(damped_frac * 100.0))) +
                                       "% stick=(" + std::to_string(static_cast<int>(std::lround(stick_x))) + "," +
                                       std::to_string(static_cast<int>(std::lround(stick_y))) + ")" +
                                       (flick.boundary_clipped ? " clipped" : "") + "]");
            pace_aim_tick(ts.iter_start_t, eff_loop_sleep_s);
            return AimFlow::ContinueTick;
        }
        last_sent_dx = 0.0;
        last_sent_dy = 0.0;
    }

    // 扣除仍在采集/触控管线中尚未反映到画面的在途位移，防止 L=1..2 延迟叠加重复推杆导致过冲。
    if (!in_flight_moves.empty()) {
        double pend_x = 0.0;
        double pend_y = 0.0;
        const double safe_kx = std::max(0.5, active_kx());
        const double safe_ky = std::max(0.5, active_ky());
        for (const auto& m : in_flight_moves) {
            pend_x += m.dx * safe_kx;
            pend_y += m.dy * safe_ky;
        }
        auto deduct_pending = [&](double err, double pend) -> double {
            if (err > 0.0 && pend > 0.0) {
                if (prof.fast_damped_first_jump && cast_gain_calibrated && (pend - err) > 14.0) {
                    return (err - pend) * 0.75;
                }
                return std::max(0.0, err - pend);
            }
            if (err < 0.0 && pend < 0.0) {
                if (prof.fast_damped_first_jump && cast_gain_calibrated && (err - pend) > 14.0) {
                    return (err - pend) * 0.75;
                }
                return std::min(0.0, err - pend);
            }
            return err;
        };
        ex = deduct_pending(ex, pend_x);
        ey = deduct_pending(ey, pend_y);
        const double default_fresh_s = (prof.strategy == CastStrategy::V040Adaptive) ? 0.15 : 0.13;
        const double fresh_window_s = (hot.v040_inflight_fresh_s >= 0.05)
            ? std::clamp(hot.v040_inflight_fresh_s, 0.05, 0.25)
            : default_fresh_s;
        const bool fresh_in_flight = (now - in_flight_moves.back().ts) <= fresh_window_s;
        const double inflight_skip_px = cast_gain_calibrated ? 9.0 : (fast_jump_done ? 20.0 : 12.0);
        if (prof.fast_damped_first_jump && fresh_in_flight && std::hypot(ex, ey) <= inflight_skip_px) {
            last_sent_dx = 0.0;
            last_sent_dy = 0.0;
            pace_aim_tick(ts.iter_start_t, eff_loop_sleep_s);
            return AimFlow::ContinueTick;
        }
    }

    // 4.0 2D 绕鱼画圈检测 + 反向制动 + 硬熔断（Hit 态免熔断）。
    double v040_extra_damp = 1.0;
    if (prof.strategy == CastStrategy::V040Adaptive) {
        const double raw_ex_for_osc = ex;
        const double raw_ey_for_osc = ey;
        const double cur_err_mag = std::hypot(raw_ex_for_osc, raw_ey_for_osc);
        const double prev_err_mag = std::hypot(prev_aim_ex, prev_aim_ey);
        // 极坐标角在距鱼心 <28px 时呈数学奇异（小幅过心抖动即翻 180°），仅在 [28, 130]px 环带累计绕鱼角。
        if (fast_jump_done && d_body_720 >= 28.0 && d_body_720 <= 130.0) {
            const double cur_ang = std::atan2(
                static_cast<double>(active_bobber_center.y) - ts.cur_fy,
                static_cast<double>(active_bobber_center.x) - ts.cur_fx);
            if (v040_has_prev_angle) {
                const double d_ang = common::wrap_rad_pi(cur_ang - v040_prev_angle_rad);
                if (std::abs(d_ang) <= 2.2) {
                    v040_orbit_angle_rad += d_ang;
                }
            }
            v040_prev_angle_rad = cur_ang;
            v040_has_prev_angle = true;
        }
        bool big_turn_or_flip = false;
        if (has_prev_aim_err && cur_err_mag > 8.0 && prev_err_mag > 8.0) {
            const double cos_turn = (prev_aim_ex * raw_ex_for_osc + prev_aim_ey * raw_ey_for_osc) /
                                    std::max(1e-6, cur_err_mag * prev_err_mag);
            if (cos_turn < 0.25) {
                big_turn_or_flip = true;
                if (cos_turn < -0.10) {
                    ++v040_dir_flips;
                }
            }
            if (prev_aim_ex * ex < 0.0 && std::abs(ex) > 6.0 && std::abs(prev_aim_ex) > 6.0) {
                ex *= 0.55;
            }
            if (prev_aim_ey * ey < 0.0 && std::abs(ey) > 6.0 && std::abs(prev_aim_ey) > 6.0) {
                ey *= 0.55;
            }
        }
        prev_aim_ex = raw_ex_for_osc;
        prev_aim_ey = raw_ey_for_osc;
        has_prev_aim_err = true;

        const double orbit_deg = std::abs(v040_orbit_angle_rad) * (180.0 / common::kPi);
        const bool solid_center_exempt =
            bh.ai_used && (bh.ai_label == ReticleClass::Solid) && (d_body_720 <= 25.0);
        if (bh.state != BobberState::Hit && !solid_center_exempt &&
            (orbit_deg >= 165.0 || v040_dir_flips >= 4)) {
            if (!v040_orbit_hold_used && d_body_720 <= 40.0) {
                v040_orbit_hold_used = true;
                last_sent_dx = 0.0;
                last_sent_dy = 0.0;
                clear_in_flight();
                pace_aim_tick(ts.iter_start_t, 0.05);
                return AimFlow::ContinueTick;
            }
            dashed_cancel_abort = true;
            res.dashed_aborted = true;
            detail::emit_info(ctx, "4.0 触发防画圈硬熔断（orbit=" +
                                       std::to_string(static_cast<int>(std::lround(orbit_deg))) +
                                       "° flips=" + std::to_string(v040_dir_flips) +
                                       " dist=" + std::to_string(static_cast<int>(std::lround(d_body_720))) +
                                       "px），立刻撤竿并跳过该点");
            return AimFlow::BreakLoop;
        }
        if (big_turn_or_flip) {
            v040_extra_damp = (v040_dir_flips >= 2) ? 0.42 : 0.60;
            if (!in_flight_moves.empty() && (now - in_flight_moves.back().ts) < 0.18) {
                last_sent_dx = 0.0;
                last_sent_dy = 0.0;
                pace_aim_tick(ts.iter_start_t, eff_loop_sleep_s);
                return AimFlow::ContinueTick;
            }
        }
    }

    // 持续顶边快退（硬顶边 0.45s/22px，软顶边 0.65s/10px）与首跳物理滑行保护可达性预判（>78px）。
    const double cur_stick_r_now = std::hypot(stick_x, stick_y);
    const double cur_err_dist_now = std::hypot(ex, ey);
    const double cur_solid_max_dist_720 = resolve_edge_saturated_solid_max_dist_720(
        hot.solid_edge_saturated_max_dist_720,
        bh.ai_used ? bh.ai_probs[static_cast<std::size_t>(ReticleClass::Solid)] : 0.0,
        std::abs(ey));
    const Point cur_aim_pt{
        static_cast<int>(std::lround(aim_tx)),
        static_cast<int>(std::lround(aim_ty)),
    };
    const bool cur_inner_shore_near_now =
        is_inner_shore_near_feet(active_bobber_center, cur_aim_pt, cur_err_dist_now);
    const bool hit_is_releasable_now =
        (bh.state == BobberState::Hit) &&
        (cur_err_dist_now <= cur_solid_max_dist_720 || cur_inner_shore_near_now);
    const bool pinned_drag_edge_now = is_stick_pinned_at_drag_edge();
    const bool hard_edge_clamped_now =
        (cur_stick_r_now >= max_stick_radius_720 * 0.92 || pinned_drag_edge_now) && cur_err_dist_now > 60.0;
    if (prof.enable_reachability_precheck && !hit_is_releasable_now &&
        aim_loop_frames >= 3 &&
        (cur_stick_r_now >= max_stick_radius_720 * 0.85 || pinned_drag_edge_now) && cur_err_dist_now > 52.0) {
        const double clamp_reset_px = hard_edge_clamped_now ? 22.0 : 10.0;
        // 摇杆已顶死物理屏边且仍差 >160px（几何必然不可达）时在 0.28s 极速止损；60..160px 仍保持 0.45s 防误杀滑行收敛。
        const double clamp_abort_s =
            (pinned_drag_edge_now && cur_err_dist_now > 160.0)
                ? 0.28
                : (hard_edge_clamped_now ? 0.45 : 0.65);
        if (persistent_clamp_since_s < 0.0) {
            persistent_clamp_since_s = now;
            persistent_clamp_best_dist_720 = cur_err_dist_now;
        } else if (cur_err_dist_now < persistent_clamp_best_dist_720 - clamp_reset_px) {
            persistent_clamp_since_s = now;
            persistent_clamp_best_dist_720 = cur_err_dist_now;
        } else if ((now - persistent_clamp_since_s) >= clamp_abort_s) {
            ++edge_clamp_streak;
            res.clamped = true;
            detail::emit_info(ctx, "0.3.7摇杆持续顶边 " +
                                       std::string(hard_edge_clamped_now ? "0.45s" : "0.65s") +
                                       " 无收敛 [dist=" +
                                       std::to_string(static_cast<int>(std::lround(cur_err_dist_now))) +
                                       "px]，快速放弃远鱼");
            return AimFlow::BreakLoop;
        }
    } else if (hit_is_releasable_now ||
               (cur_stick_r_now < max_stick_radius_720 * 0.80 && !pinned_drag_edge_now) ||
               cur_err_dist_now <= 34.0) {
        persistent_clamp_since_s = -1.0;
        persistent_clamp_best_dist_720 = 1e9;
    }

    const bool first_jump_still_gliding = should_guard_first_jump_glide(FirstJumpGlideGuardInput{
        /*fast_jump_done=*/fast_jump_done,
        /*first_jump_was_clipped=*/fast_jump_was_clipped,
        /*elapsed_since_first_jump_s=*/(fast_jump_ts > 0.0) ? (now - fast_jump_ts) : 1e9,
        /*glide_guard_s=*/hot.first_jump_glide_guard_s,
        /*last_bobber_step_720=*/last_bobber_step_720,
    });
    if (prof.enable_reachability_precheck && bh.state == BobberState::Miss && cur_err_dist_now > 78.0 &&
        !first_jump_still_gliding &&
        aim_loop_frames >= 3 && in_flight_moves.empty() && last_bobber_step_720 <= 16.0) {
        const double safe_kx = std::max(1.0, active_kx());
        const double safe_ky = std::max(1.0, active_ky());
        const double req_sx = stick_x + ex / safe_kx;
        const double req_sy = stick_y + ey / safe_ky;
        const double req_stick_r = std::hypot(req_sx, req_sy);
        const double req_ax = cast_pt.x + req_sx * s;
        const double req_ay = cast_pt.y + req_sy * s;
        const bool req_beyond_rect =
            (req_ax < static_cast<double>(drag_x0) - 24.0 * s) ||
            (req_ax > static_cast<double>(drag_x1) + 24.0 * s) ||
            (req_ay < static_cast<double>(drag_y0) - 24.0 * s) ||
            (req_ay > static_cast<double>(drag_y1) + 24.0 * s);
        if ((cur_stick_r_now >= max_stick_radius_720 * 0.90 && req_stick_r > max_stick_radius_720 * 1.18) ||
            (pinned_drag_edge_now && req_beyond_rect)) {
            if (++reachability_clamp_streak >= 2) {
                ++edge_clamp_streak;
                res.clamped = true;
                detail::emit_info(ctx, "0.3.7可达性预判超限 [dist=" +
                                           std::to_string(static_cast<int>(std::lround(cur_err_dist_now))) +
                                           "px req_r=" + std::to_string(static_cast<int>(std::lround(req_stick_r))) +
                                           "px]，提前结束并重靠岸");
                return AimFlow::BreakLoop;
            }
        } else {
            reachability_clamp_streak = 0;
        }
    } else {
        reachability_clamp_streak = 0;
    }

    const double near_miss_max_dist = prof.verify_fish_before_release ? 34.0 : 32.0;
    const bool near_miss = (bh.state == BobberState::Miss) && (dist <= near_miss_max_dist);
    near_miss_streak = near_miss ? (near_miss_streak + 1) : 0;
    const bool target_stale_for_probe =
        has_live_fish_fn && !prof.fast_damped_first_jump &&
        is_target_stale_for_micro_probe(now - last_real_fish_obs_t);
    const int v037_sweep_min_streak =
        (prof.strategy == CastStrategy::V040Adaptive) ? 3 : ((dist <= 14.0) ? 3 : 2);
    const bool v037_occluded_sweep_ready =
        prof.fast_damped_first_jump && near_miss && (near_miss_streak >= v037_sweep_min_streak) &&
        (prof.strategy != CastStrategy::V040Adaptive || v037_occluded_sweep_steps < 2);
    if (!target_stale_for_probe && near_miss && dist <= 12.0 && !v037_occluded_sweep_ready &&
        (!prof.verify_fish_before_release || near_miss_streak < 3)) {
        last_sent_dx = 0.0;
        last_sent_dy = 0.0;
        pace_aim_tick(ts.iter_start_t, prof.fast_damped_first_jump ? eff_loop_sleep_s : 0.06);
        return AimFlow::ContinueTick;
    }
    bool used_probing_sweep = false;
    if (target_stale_for_probe && near_miss) {
        // #1533：目标速度样本过期后不抑制微扫，沿最近位置执行有界六方向微扫；扫完仍未转实线即提前取消。
        if (stale_micro_probe_steps >= kAimStaleMicroProbeMaxSteps) {
            early_stopped = true;
            early_stop_reason = "target_lost";
            detail::emit_info(ctx, "提前结束瞄准：target_lost（过期目标六向微扫未触发实线）");
            return AimFlow::BreakLoop;
        }
        constexpr std::array<std::pair<double, double>, 6> kStaleHexMicroSweep = {{
            {6.0, 0.0}, {3.0, 5.2}, {-3.0, 5.2},
            {-6.0, 0.0}, {-3.0, -5.2}, {3.0, -5.2},
        }};
        const auto [ox, oy] = kStaleHexMicroSweep[
            static_cast<std::size_t>(stale_micro_probe_steps) % kStaleHexMicroSweep.size()];
        ex += ox;
        ey += oy;
        stale_micro_probe_active = true;
        ++stale_micro_probe_steps;
        used_probing_sweep = true;
    } else if (v037_occluded_sweep_ready) {
        if (prof.strategy == CastStrategy::V040Adaptive) {
            const double sw = std::min(eff_v037_micro_sweep_step_720, 8.0);
            const double oy = (v037_occluded_sweep_steps == 0) ? -sw : sw;
            ey += oy;
        } else {
            const double v_sp_720 = prof.predictive_lead ? (tracker.speed() / s) : 0.0;
            const double sw = eff_v037_micro_sweep_step_720;
            double ox = 0.0;
            double oy = 0.0;
            if (v_sp_720 >= 15.0) {
                const double ux = (tracker.vx() / s) / v_sp_720;
                const double uy = (tracker.vy() / s) / v_sp_720;
                const double px = -uy;
                const double py = ux;
                const std::array<std::pair<double, double>, 4> kV037VelSweep = {{
                    {(sw * 1.4) * ux, (sw * 1.4) * uy},
                    {(sw * 2.4) * ux, (sw * 2.4) * uy},
                    {(sw * 1.1) * px, (sw * 1.1) * py},
                    {(-sw * 1.1) * px, (-sw * 1.1) * py},
                }};
                std::tie(ox, oy) = kV037VelSweep[
                    static_cast<std::size_t>(v037_occluded_sweep_steps) % kV037VelSweep.size()];
            } else {
                const std::array<std::pair<double, double>, 4> kV037OccludedSweep = {{
                    {0.0, -sw}, {0.0, sw}, {sw, 0.0}, {-sw, 0.0},
                }};
                std::tie(ox, oy) = kV037OccludedSweep[
                    static_cast<std::size_t>(v037_occluded_sweep_steps) % kV037OccludedSweep.size()];
            }
            ex += ox;
            ey += oy;
        }
        ++v037_occluded_sweep_steps;
        used_probing_sweep = true;
    } else if (near_miss && !prof.disable_near_miss_probing) {
        if (prof.verify_fish_before_release && near_miss_streak >= 3) {
            constexpr std::array<std::pair<double, double>, 6> kHexMicroSweep = {{
                {6.0, 0.0}, {3.0, 5.2}, {-3.0, 5.2},
                {-6.0, 0.0}, {-3.0, -5.2}, {3.0, -5.2},
            }};
            const auto [ox, oy] = kHexMicroSweep[static_cast<std::size_t>(micro_idx) % kHexMicroSweep.size()];
            ex += ox;
            ey += oy;
            ++micro_idx;
            used_probing_sweep = true;
        } else {
            const auto [ox, oy] = detail::reticle_near_miss_offset(dist, near_miss_streak, micro_idx);
            if (ox != 0.0 || oy != 0.0) {
                ex += ox;
                ey += oy;
                ++micro_idx;
                used_probing_sweep = true;
            }
        }
    }

    const bool recover_lost_hit =
        !prof.verify_fish_before_release &&
        (bh.state == BobberState::Miss) && (best_hit_t >= 0.0) &&
        ((now - best_hit_t) <= 0.60) && (best_hit_d <= 36.0) &&
        (!last_sync_saw_fish || fish_miss_ticks >= 1) && (lost_hit_recover_tries < 2);
    double next_sx = 0.0;
    double next_sy = 0.0;
    if (recover_lost_hit) {
        ++lost_hit_recover_tries;
        next_sx = best_hit_sx;
        next_sy = best_hit_sy;
    } else if (prof.strategy == CastStrategy::V040Adaptive) {
        std::tie(next_sx, next_sy) = detail::reticle_damped_vector_v040(
            stick_x, stick_y, ex, ey, active_kx(), active_ky(), cast_gain_calibrated, v040_extra_damp);
    } else if (prof.fast_damped_first_jump) {
        std::tie(next_sx, next_sy) = detail::reticle_deadbeat_vector_v037(
            stick_x, stick_y, ex, ey, active_kx(), active_ky(), cast_gain_calibrated);
    } else {
        next_sx = detail::reticle_deadbeat_axis(stick_x, ex, active_kx());
        next_sy = detail::reticle_deadbeat_axis(stick_y, ey, active_ky());
    }
    if (use_online_calib) {
        reticle_aim_calib().record_trial_motion(/*is_direct=*/false, used_probing_sweep, recover_lost_hit);
    }
    const double next_len = std::hypot(next_sx, next_sy);
    const bool radial_clipped = (next_len > max_stick_radius_720);
    if (radial_clipped) {
        const AntiWindupStickStep aw_clip = compute_reticle_anti_windup_step(
            stick_x, stick_y, next_sx - stick_x, next_sy - stick_y,
            1.0, 1.0, max_stick_radius_720, max_stick_radius_720);
        next_sx = aw_clip.next_sx;
        next_sy = aw_clip.next_sy;
    }
    const int raw_ax = static_cast<int>(std::lround(cast_pt.x + next_sx * s));
    const int raw_ay = static_cast<int>(std::lround(cast_pt.y + next_sy * s));
    const int ax = std::clamp(raw_ax, drag_x0, drag_x1);
    const int ay = std::clamp(raw_ay, drag_y0, drag_y1);
    const bool rect_clipped = (ax != raw_ax) || (ay != raw_ay);
    if (radial_clipped || rect_clipped) {
        const bool stuck_at_edge =
            (cur_stick_r_now >= max_stick_radius_720 * 0.92 || is_stick_pinned_at_drag_edge()) &&
            std::hypot(last_sent_dx, last_sent_dy) < 4.0;
        const bool v037_still_gliding =
            prof.fast_damped_first_jump &&
            (first_jump_still_gliding || std::hypot(ex, ey) <= 18.0 || last_bobber_step_720 > 16.0 ||
             (!stuck_at_edge && !in_flight_moves.empty()));
        if (!v037_still_gliding) {
            const bool new_clamp_event = (edge_clamp_streak == 0);
            ++edge_clamp_streak;
            const int req_edge_clamp_frames =
                resolve_aim_edge_clamp_streak_frames(hot.aim_min_loop_period_ms);
            if (edge_clamp_streak >= req_edge_clamp_frames ||
                (new_clamp_event &&
                 early_stop_guard.note_clamp_timeout(aim_target_id) == AimEarlyStopReason::OutOfRange)) {
                early_stopped = true;
                early_stop_reason = "out_of_range";
                res.clamped = true;
                return AimFlow::BreakLoop;
            }
        } else {
            edge_clamp_streak = 0;
        }
    } else {
        edge_clamp_streak = 0;
    }
    if (commit_stick_move(ax, ay, now)) {
        first_live_snap = false;
    }
    pace_aim_tick(ts.iter_start_t, eff_loop_sleep_s);
    return AimFlow::NextStep;
}

} // namespace aim_internal
} // namespace petit
