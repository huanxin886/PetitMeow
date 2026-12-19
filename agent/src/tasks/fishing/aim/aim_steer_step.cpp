#include "aim_session.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <string>
#include <tuple>
#include <utility>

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

void AimSession::cancel_cast(bool already_invalid) {
    const double cancel_t0 = ctx.clock->now_s();
    if (!already_invalid && !ctx.should_stop()) {
        const int cancel_x_max = std::max(safe_x1, std::max(0, frame_w - 20));
        const int cancel_x = std::clamp(static_cast<int>(std::lround(cast_pt.x + kCancelOffsetX720 * s)),
                                        safe_x0, cancel_x_max);
        const int cancel_y = std::clamp(static_cast<int>(std::lround(cast_pt.y + kCancelOffsetY720 * s)),
                                        safe_y0, safe_y1);
        auto slide_touch = [&](int tx, int ty, int steps, double final_sleep_s) -> bool {
            const int sx0 = cur_ax;
            const int sy0 = cur_ay;
            for (int step = 1; step <= steps && !ctx.should_stop(); ++step) {
                const int sx = sx0 + (tx - sx0) * step / steps;
                const int sy = sy0 + (ty - sy0) * step / steps;
                if (!ctx.touch->move(0, sx, sy)) return false;
                cur_ax = sx;
                cur_ay = sy;
                ctx.clock->sleep_s(step < steps ? 0.020 : final_sleep_s);
            }
            return true;
        };
        const bool reached_cancel = slide_touch(cancel_x, cancel_y, 6, 0.22);
        if (reached_cancel && !ctx.should_stop() && ctx.frames != nullptr && ctx.hud_probe != nullptr) {
            if (auto chk = ctx.frames->capture(); chk.ok() && !chk.value.empty()) {
                const auto knob_chk = BobberDetector::detect_cast_knob_red_invalid(
                    chk.value.view(), *ctx.mapper, cast_pt);
                if (!knob_chk.is_red_invalid) {
                    const int dry_x = std::clamp(cast_pt.x, safe_x0, safe_x1);
                    const int dry_y = std::clamp(static_cast<int>(std::lround(cast_pt.y + 150.0 * s)),
                                                 safe_y0, safe_y1);
                    (void)slide_touch(dry_x, dry_y, 4, 0.16);
                }
            }
        }
    }
    if (!ctx.touch->up(0)) ctx.touch->release_all();
    if (!ctx.should_stop()) {
        ctx.clock->sleep_s(0.15);
        if (authorize_release && ctx.should_stop()) {
            res.cancelled = true;
            res.cast_released = false;
            return;
        }
        if (ctx.frames && ctx.hud_probe) {
            bool idle_restored = false;
            int polls_used = 0;
            Image last_after_cap;
            constexpr int kMaxPolls = 8;
            for (int poll = 0; poll < kMaxPolls && !ctx.should_stop(); ++poll) {
                ++polls_used;
                if (auto after_cap = ctx.frames->capture(); after_cap.ok() && !after_cap.value.empty()) {
                    if (ctx.hud_probe->is_idle_hud(after_cap.value.view(), *ctx.mapper)) {
                        idle_restored = true;
                        break;
                    }
                    last_after_cap = std::move(after_cap.value);
                }
                if (poll + 1 < kMaxPolls) ctx.clock->sleep_s(0.11);
            }
            (void)polls_used;
            PETIT_DBG_LOG(ctx, "[AIM] cancel_cast already_invalid=" + std::to_string(already_invalid ? 1 : 0) +
                                   " polls=" + std::to_string(polls_used) +
                                   " idle=" + std::to_string(idle_restored ? 1 : 0) +
                                   " dt_ms=" + std::to_string(static_cast<int>(std::lround((ctx.clock->now_s() - cancel_t0) * 1000.0))));
            if (!idle_restored && !ctx.should_stop() && !last_after_cap.empty()) {
                detail::emit_info(ctx, "取消抛竿后仍未恢复空闲HUD，执行收竿兜底");
                (void)retract_if_line_still_active(ctx, last_after_cap.view(), 0.0);
            }
        }
    }
    res.cancelled = true;
    res.cast_released = false;
    telem.cancel_ms += std::max(0.0, (ctx.clock->now_s() - cancel_t0) * 1000.0);
}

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
        stick_x, stick_y, err_dx_720, err_dy_720, 1.0 / kx, 1.0 / ky, max_step_720, kMaxStickRadius720);
    if (min_delta_720 > 0.0 && std::hypot(aw.delta_sx, aw.delta_sy) < min_delta_720) return false;
    const int nax = std::clamp(static_cast<int>(std::lround(cast_pt.x + aw.next_sx * s)), safe_x0, safe_x1);
    const int nay = std::clamp(static_cast<int>(std::lround(cast_pt.y + aw.next_sy * s)), safe_y0, safe_y1);
    return commit_stick_move(nax, nay, ts);
}

AimFlow AimSession::run_steer_step(AimTickState& ts) {
    const BobberHit& bh = ts.bh;
    const double now = ts.now;
    const double d_body_720 = ts.d_body_720;
    const double d_center_720 = ts.d_center_720;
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
        detail::emit_info(ctx, std::string(prefix) + "reticle_cls=" + std::string(cls_str) +
                                   " conf=" + std::to_string(conf_pct) +
                                   "% dist=" + std::to_string(static_cast<int>(std::lround(d_body_720))) +
                                   "px ellip=" + std::to_string(static_cast<int>(std::lround(d_center_720))) +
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
                /*calibrated=*/true, kMaxStickRadius720);
            const int raw_ax = static_cast<int>(std::lround(cast_pt.x + flick.next_sx * s));
            const int raw_ay = static_cast<int>(std::lround(cast_pt.y + flick.next_sy * s));
            const int ax = std::clamp(raw_ax, safe_x0, safe_x1);
            const int ay = std::clamp(raw_ay, safe_y0, safe_y1);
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
                ctx.clock->sleep_s(kCastDirectSettleS);
                return AimFlow::ContinueTick;
            }
        }
    }

    // #712/#727 V034Classic DPI 补偿首步直达 + Anti-Windup（<= 0.95*R_max）。
    if (cast_strategy == CastStrategy::V034Classic && !v034_first_miss_jump_done &&
        bh.state == BobberState::Miss && dist > 95.0) {
        if (try_commit_anti_windup_nudge(
                ex * 0.85, ey * 0.85,
                std::max(1.0, reticle_aim_calib().live_kx()),
                std::max(1.0, reticle_aim_calib().live_ky()),
                kMaxStickRadius720 * 0.85, 0.0, now)) {
            v034_first_miss_jump_done = true;
            ctx.clock->sleep_s(prof.loop_sleep_s);
            return AimFlow::ContinueTick;
        }
    }

    // 0.3.7 极速精准：直接基于物理短边/DPI 归一化标称增益执行 85% 确定性阻尼首跳（>45px）。
    if (prof.fast_damped_first_jump && !fast_jump_done &&
        bh.state != BobberState::Red && bh.state != BobberState::Hit &&
        dist > prof.fast_first_jump_min_dist_720) {
        const double safe_kx = std::max(0.50, active_kx());
        const double safe_ky = std::max(0.50, active_ky());
        const double damped_frac = cast_gain_calibrated
            ? std::min(0.94, eff_v037_first_jump_frac + 0.06)
            : (v037_has_session_prior ? std::min(0.92, eff_v037_first_jump_frac + 0.04) : eff_v037_first_jump_frac);
        const MobileFlickStickTarget flick = compute_mobile_flick_stick_target(
            stick_x, stick_y, ex * damped_frac, ey * damped_frac,
            safe_kx, safe_ky, /*calibrated=*/true, kMaxStickRadius720);
        const int raw_ax = static_cast<int>(std::lround(cast_pt.x + flick.next_sx * s));
        const int raw_ay = static_cast<int>(std::lround(cast_pt.y + flick.next_sy * s));
        const int ax = std::clamp(raw_ax, safe_x0, safe_x1);
        const int ay = std::clamp(raw_ay, safe_y0, safe_y1);
        bool moved = false;
        if (!authorize_release || !ctx.should_stop()) {
            // Unity UI IBeginDragHandler 需先越过 pixelDragThreshold 再触发 OnDrag，拆 3 段微斜坡消除 500ms 冻结。
            const double jump_px = std::hypot(static_cast<double>(ax - cur_ax), static_cast<double>(ay - cur_ay));
            if (std::hypot(stick_x, stick_y) < 4.0 && jump_px >= 16.0 * s) {
                const double frac1 = std::clamp(std::max(0.20, (14.0 * s) / jump_px), 0.20, 0.50);
                const int mid1_x = std::clamp(static_cast<int>(std::lround(cur_ax + (ax - cur_ax) * frac1)), safe_x0, safe_x1);
                const int mid1_y = std::clamp(static_cast<int>(std::lround(cur_ay + (ay - cur_ay) * frac1)), safe_y0, safe_y1);
                const int mid2_x = std::clamp(static_cast<int>(std::lround(cur_ax + (ax - cur_ax) * 0.65)), safe_x0, safe_x1);
                const int mid2_y = std::clamp(static_cast<int>(std::lround(cur_ay + (ay - cur_ay) * 0.65)), safe_y0, safe_y1);
                bool ok = ctx.touch->move(0, mid1_x, mid1_y);
                if (ok) {
                    ctx.clock->sleep_s(0.012);
                    ok = (!authorize_release || !ctx.should_stop()) && ctx.touch->move(0, mid2_x, mid2_y);
                }
                if (ok) {
                    ctx.clock->sleep_s(0.012);
                    ok = (!authorize_release || !ctx.should_stop()) && ctx.touch->move(0, ax, ay);
                }
                moved = ok;
            } else {
                moved = ctx.touch->move(0, ax, ay);
            }
        }
        if (moved) {
            fast_jump_done = true;
            last_step_was_direct = true;
            last_step_boundary_clipped = flick.boundary_clipped || (ax != raw_ax) || (ay != raw_ay);
            if (last_step_boundary_clipped) v037_ever_clipped = true;
            if (use_online_calib) {
                reticle_aim_calib().record_trial_motion(/*is_direct=*/true, /*is_probing=*/false, /*is_retry=*/false);
            }
            last_sent_dx = static_cast<double>(ax - cur_ax) / s;
            last_sent_dy = static_cast<double>(ay - cur_ay) / s;
            push_in_flight(last_sent_dx, last_sent_dy, ctx.clock->now_s());
            stick_x = static_cast<double>(ax - cast_pt.x) / s;
            stick_y = static_cast<double>(ay - cast_pt.y) / s;
            cur_ax = ax;
            cur_ay = ay;
            detail::emit_info(ctx, "0.3.7直达首跳 [dist=" + std::to_string(static_cast<int>(std::lround(dist))) +
                                       "px scale=" + std::to_string(static_cast<int>(std::lround(damped_frac * 100.0))) +
                                       "% stick=(" + std::to_string(static_cast<int>(std::lround(stick_x))) + "," +
                                       std::to_string(static_cast<int>(std::lround(stick_y))) + ")" +
                                       (flick.boundary_clipped ? " clipped" : "") + "]");
            ctx.clock->sleep_s(eff_loop_sleep_s);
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
        const bool fresh_in_flight = (now - in_flight_moves.back().ts) <= 0.13;
        const double inflight_skip_px = cast_gain_calibrated ? 9.0 : (fast_jump_done ? 20.0 : 12.0);
        if (prof.fast_damped_first_jump && fresh_in_flight && std::hypot(ex, ey) <= inflight_skip_px) {
            last_sent_dx = 0.0;
            last_sent_dy = 0.0;
            ctx.clock->sleep_s(eff_loop_sleep_s);
            return AimFlow::ContinueTick;
        }
    }

    // Astra 10b §5.3 可达性预判：首跳落地稳定且连续 2 帧顶边仍超 1.18*R_max 时提前退出重靠岸。
    if (prof.enable_reachability_precheck && bh.state == BobberState::Miss && std::hypot(ex, ey) > 45.0 &&
        aim_loop_frames >= 3 && in_flight_moves.empty() && last_bobber_step_720 <= 16.0) {
        const double safe_kx = std::max(1.0, active_kx());
        const double safe_ky = std::max(1.0, active_ky());
        const double cur_stick_r = std::hypot(stick_x, stick_y);
        const double req_stick_r = std::hypot(stick_x + ex / safe_kx, stick_y + ey / safe_ky);
        if (cur_stick_r >= kMaxStickRadius720 * 0.90 && req_stick_r > kMaxStickRadius720 * 1.18) {
            if (++reachability_clamp_streak >= 2) {
                ++edge_clamp_streak;
                res.clamped = true;
                detail::emit_info(ctx, "0.3.7可达性预判超限 [dist=" +
                                           std::to_string(static_cast<int>(std::lround(std::hypot(ex, ey)))) +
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
    const int v037_sweep_min_streak = (dist <= 14.0) ? 3 : 2;
    const bool v037_occluded_sweep_ready =
        prof.fast_damped_first_jump && near_miss && (near_miss_streak >= v037_sweep_min_streak);
    if (near_miss && dist <= 12.0 && !v037_occluded_sweep_ready &&
        (!prof.verify_fish_before_release || near_miss_streak < 3)) {
        last_sent_dx = 0.0;
        last_sent_dy = 0.0;
        ctx.clock->sleep_s(prof.fast_damped_first_jump ? eff_loop_sleep_s : 0.06);
        return AimFlow::ContinueTick;
    }
    bool used_probing_sweep = false;
    if (v037_occluded_sweep_ready) {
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
    if (next_len > kMaxStickRadius720) {
        const AntiWindupStickStep aw_clip = compute_reticle_anti_windup_step(
            stick_x, stick_y, next_sx - stick_x, next_sy - stick_y,
            1.0, 1.0, kMaxStickRadius720, kMaxStickRadius720);
        next_sx = aw_clip.next_sx;
        next_sy = aw_clip.next_sy;
        const bool v037_still_gliding =
            prof.fast_damped_first_jump &&
            (std::hypot(ex, ey) <= 18.0 || last_bobber_step_720 > 16.0 || !in_flight_moves.empty());
        if (!v037_still_gliding) {
            if (++edge_clamp_streak >= 2) {
                res.clamped = true;
                return AimFlow::BreakLoop;
            }
        } else {
            edge_clamp_streak = 0;
        }
    } else {
        edge_clamp_streak = 0;
    }
    const int ax = std::clamp(static_cast<int>(std::lround(cast_pt.x + next_sx * s)), safe_x0, safe_x1);
    const int ay = std::clamp(static_cast<int>(std::lround(cast_pt.y + next_sy * s)), safe_y0, safe_y1);
    (void)commit_stick_move(ax, ay, now);
    ctx.clock->sleep_s(eff_loop_sleep_s);
    return AimFlow::NextStep;
}

} // namespace aim_internal
} // namespace petit
